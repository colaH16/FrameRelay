#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "capture.hpp"
#include "capture_error.hpp"
#include "client_box.hpp"
#include "window_sample.hpp"
#include <exception>

// Win32 and classic COM first: unknwn.h must precede winrt/base.h so C++/WinRT
// enables classic COM interop (com_ptr::as<> to IDirect3DDxgiInterfaceAccess).
#include <windows.h>
#include <unknwn.h>
#include <inspectable.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
// WGC interop headers need windows.h, inspectable.h and dxgi.h above.
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include "frame_trace.hpp"
#include "wgc_trace.hpp"
#include "gpu_fence.hpp"
#include "gpu_profile.hpp"
#include "gpu_trace.hpp"
#include "profile_writer.hpp"
#include "qpc.hpp"
#include "wgc_trial.hpp"
#include "probe.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "windowsapp.lib")

using Microsoft::WRL::ComPtr;

namespace {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wdx = winrt::Windows::Graphics::DirectX;

// AC-037. Older projections can still build the control and pool trials.
template<class Session>
fr::trial::Status configure_interval(const Session& s, int64_t wanted, fr::trial::Config& config)
{
    using namespace fr::trial;
    using winrt::Windows::Foundation::TimeSpan;
    constexpr bool projected=requires { s.MinUpdateInterval(); s.MinUpdateInterval(TimeSpan{}); };
#ifdef FR_REQUIRE_WGC_INTERVAL
    static_assert(projected, "This build needs the Windows SDK 26100+ MinUpdateInterval projection");
#endif
    if constexpr (projected) {
        using winrt::Windows::Foundation::Metadata::ApiInformation;
        try {
            if (!ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval"))
                return Status::unsupported;
            if (wanted) s.MinUpdateInterval(TimeSpan{wanted});
            config.interval = s.MinUpdateInterval().count();
            return readback(wanted,config.interval);
        } catch (...) { return Status::failed; }
    }
    return Status::unsupported;
}

constexpr char kShader[] = R"hlsl(
Texture2D<float4> Source : register(t0);
RWByteAddressBuffer Output : register(u0);
cbuffer Params : register(b0)
{
    uint Width;
    uint Height;
    uint Blocks;   // 6-pixel blocks per row
    uint Reserved;
};

#if HDR
static const float3 LumaWeights = float3(0.2627, 0.6780, 0.0593); // BT.2020
static const float2 ChromaScale = float2(1.8814, 1.4746);

static const float3x3 Bt709ToBt2020 =
{
    0.627403896, 0.329283038, 0.043313066,
    0.069097289, 0.919540395, 0.011362316,
    0.016391439, 0.088013308, 0.895595253
};

float3 LoadRgb(int x, int y)
{
    x = clamp(x, 0, (int)Width - 1);
    // Negative scRGB is valid wide gamut; only bound it so infinities are tame.
    float3 c = clamp(Source.Load(int3(x, y, 0)).rgb, -512.0, 512.0);
    // scRGB 1.0 = 80 nits; PQ 1.0 = 10000 nits.
    float3 l = saturate(mul(Bt709ToBt2020, c) * (80.0 / 10000.0));
    float3 p = pow(l, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
}
#else
static const float3 LumaWeights = float3(0.2126, 0.7152, 0.0722); // BT.709
static const float2 ChromaScale = float2(1.8556, 1.5748);

// The UNORM view yields normalized, already gamma-encoded R'G'B'.
float3 LoadRgb(int x, int y)
{
    return Source.Load(int3(clamp(x, 0, (int)Width - 1), y, 0)).rgb;
}
#endif

float Luma(float3 c)
{
    return dot(c, LumaWeights);
}

uint QuantY(float3 c)
{
    return (uint)clamp(floor(64.0 + 876.0 * Luma(c) + 0.5), 64.0, 940.0);
}

// Chroma co-sited with the even pixel, 1-2-1 filter. x = Cb, y = Cr.
uint2 QuantC(float3 a, float3 b, float3 c)
{
    float3 m = 0.25 * a + 0.5 * b + 0.25 * c;
    float y = Luma(m);
    float2 uv = float2((m.b - y) / ChromaScale.x, (m.r - y) / ChromaScale.y);
    return (uint2)clamp(floor(512.0 + 896.0 * uv + 0.5), 64.0, 960.0);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Blocks || id.y >= Height)
        return;

    int x = (int)(id.x * 6);
    int y = (int)id.y;
    float3 before = LoadRgb(x - 1, y);
    float3 p0 = LoadRgb(x, y);
    float3 p1 = LoadRgb(x + 1, y);
    float3 p2 = LoadRgb(x + 2, y);
    float3 p3 = LoadRgb(x + 3, y);
    float3 p4 = LoadRgb(x + 4, y);
    float3 p5 = LoadRgb(x + 5, y);

    uint2 c0 = QuantC(before, p0, p1);
    uint2 c2 = QuantC(p1, p2, p3);
    uint2 c4 = QuantC(p3, p4, p5);

    uint4 words;
    words.x = c0.x       | (QuantY(p0) << 10) | (c0.y << 20);
    words.y = QuantY(p1) | (c2.x << 10)       | (QuantY(p2) << 20);
    words.z = c2.y       | (QuantY(p3) << 10) | (c4.x << 20);
    words.w = QuantY(p4) | (c4.y << 10)       | (QuantY(p5) << 20);
    Output.Store4((id.y * Blocks + id.x) * 16, words);
}

// Packs sixteen 10-bit codes into five little-endian words, first code lowest.
void StorePacked(uint address, uint4 s[4])
{
    uint4 words;
    words.x = s[0].x | (s[0].y << 10) | (s[0].z << 20) | (s[0].w << 30);
    words.y = (s[0].w >> 2) | (s[1].x << 8) | (s[1].y << 18) | (s[1].z << 28);
    words.z = (s[1].z >> 4) | (s[1].w << 6) | (s[2].x << 16) | (s[2].y << 26);
    words.w = (s[2].y >> 6) | (s[2].z << 4) | (s[2].w << 14) | (s[3].x << 24);
    Output.Store4(address, words);
    Output.Store(address + 16,
        (s[3].x >> 8) | (s[3].y << 2) | (s[3].z << 12) | (s[3].w << 22));
}

// One thread per 16x2 tile; here Blocks is the number of tiles per row.
[numthreads(8, 8, 1)]
void main420(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Blocks || id.y >= Height / 2)
        return;

    int x = (int)(id.x * 16);
    int y = (int)(id.y * 2);
    const uint4 zero = uint4(0, 0, 0, 0);
    uint4 top[4] = { zero, zero, zero, zero };
    uint4 bottom[4] = { zero, zero, zero, zero };
    uint4 chroma[4] = { zero, zero, zero, zero };
    [loop]
    for (uint q = 0; q < 4; ++q)
    {
        int qx = x + (int)(q * 4);
        float3 t0 = LoadRgb(qx, y);
        float3 t1 = LoadRgb(qx + 1, y);
        float3 t2 = LoadRgb(qx + 2, y);
        float3 t3 = LoadRgb(qx + 3, y);
        float3 b0 = LoadRgb(qx, y + 1);
        float3 b1 = LoadRgb(qx + 1, y + 1);
        float3 b2 = LoadRgb(qx + 2, y + 1);
        float3 b3 = LoadRgb(qx + 3, y + 1);
        float3 m0 = 0.25 * (t0 + t1 + b0 + b1);
        float3 m1 = 0.25 * (t2 + t3 + b2 + b3);
        top[q] = uint4(QuantY(t0), QuantY(t1), QuantY(t2), QuantY(t3));
        bottom[q] = uint4(QuantY(b0), QuantY(b1), QuantY(b2), QuantY(b3));
        chroma[q] = uint4(QuantC(m0, m0, m0), QuantC(m1, m1, m1));
    }

    uint address = (id.y * Blocks + id.x) * 60;
    StorePacked(address, top);
    StorePacked(address + 20, bottom);
    StorePacked(address + 40, chroma);
}
)hlsl";

[[noreturn]] void fail(automatic::Label what, HRESULT hr)
{
    throw automatic::CaptureError(what, static_cast<uint32_t>(hr));
}

void check(HRESULT hr, automatic::Label what)
{
    if (FAILED(hr))
        fail(what, hr);
}

// Runs a WinRT call, turning winrt::hresult_error (not a std::exception) into a
// std::runtime_error with a fixed message plus the code; the WinRT message text
// is deliberately dropped.
template <class F>
decltype(auto) winrt_call(automatic::Label what, F&& f)
{
    try {
        return std::forward<F>(f)();
    } catch (const winrt::hresult_error& e) {
        fail(what, static_cast<HRESULT>(static_cast<int32_t>(e.code())));
    }
}

// Returns a captured frame's buffer to the pool on every path.
class FrameGuard {
public:
    explicit FrameGuard(wgc::Direct3D11CaptureFrame frame) : frame_(std::move(frame)) {}
    ~FrameGuard()
    {
        if (frame_) {
            try {
                frame_.Close();
            } catch (...) {
            }
        }
    }
    FrameGuard(const FrameGuard&) = delete;
    FrameGuard& operator=(const FrameGuard&) = delete;
    const wgc::Direct3D11CaptureFrame& get() const { return frame_; }

private:
    wgc::Direct3D11CaptureFrame frame_;
};

ComPtr<ID3DBlob> compile_shader(bool hdr, bool packed420)
{
    const D3D_SHADER_MACRO macros[] = {{"HDR", hdr ? "1" : "0"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, "v210.hlsl", macros, nullptr,
        packed420 ? "main420" : "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        code.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(hr)) {
        std::string message = std::string(hdr ? "HDR " : "SDR ") +
            (packed420 ? "packed 4:2:0" : "v210") + " shader compilation failed";
        if (errors && errors->GetBufferSize() > 0) {
            message += ": ";
            message.append(static_cast<const char*>(errors->GetBufferPointer()),
                errors->GetBufferSize());
            while (!message.empty() && (message.back() == '\0' || message.back() == '\n'))
                message.pop_back();
        }
        // Compiler output stays local to this exception. App diagnostics
        // expose only the fixed pipeline stage for arbitrary runtime errors.
        throw std::runtime_error(message + automatic::CaptureError::code_string(static_cast<uint32_t>(hr)));
    }
    return code;
}

// Compiles each variant at most once per process, on first use.
template <bool Hdr, bool Packed420>
ID3DBlob* cached_shader()
{
    static const ComPtr<ID3DBlob> blob = compile_shader(Hdr, Packed420);
    return blob.Get();
}

// DuplicateOutput1 needs per-monitor-v2 awareness, which also keeps
// DesktopCoordinates in physical pixels.
class DpiScope {
public:
    DpiScope()
        : old_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~DpiScope()
    {
        if (old_)
            SetThreadDpiAwarenessContext(old_);
    }
    DpiScope(const DpiScope&) = delete;
    DpiScope& operator=(const DpiScope&) = delete;

private:
    DPI_AWARENESS_CONTEXT old_;
};

// AC-029. All rectangles must use physical pixels. Only a decorated item
// needs a DWM query. Never infer the client origin from symmetric padding.
automatic::Box measure_client(HWND window, HMONITOR monitor, int32_t item_w, int32_t item_h)
{
    const DpiScope dpi;
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    RECT local{};
    if (!AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
            DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) ||
        !GetMonitorInfoW(monitor, &mi) || !(mi.dwFlags & MONITORINFOF_PRIMARY) ||
        IsIconic(window) || !GetClientRect(window, &local))
        throw automatic::CaptureError("Cannot verify fullscreen client");

    POINT a{local.left, local.top}, b{local.right, local.bottom};
    if (!ClientToScreen(window, &a) || !ClientToScreen(window, &b) || IsIconic(window))
        throw automatic::CaptureError("Cannot map fullscreen client");
    const automatic::Rect client{std::min(a.x,b.x), std::min(a.y,b.y),
                                 std::max(a.x,b.x), std::max(a.y,b.y)};
    const auto rect = [](const RECT& r) -> automatic::Rect {
        return {r.left, r.top, r.right, r.bottom};
    };
    const auto screen = rect(mi.rcMonitor);
    if (client != screen)
        throw automatic::CaptureError("Client no longer fills primary display");
    const auto extent = automatic::detail::extent(client);
    if (!extent)
        throw automatic::CaptureError("Invalid client dimensions");
    std::optional<automatic::Rect> frame, outer;
    if (extent->w != item_w || extent->h != item_h) {
        RECT bounds{};
        if (DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS,
                                  &bounds, sizeof bounds) == S_OK)
            frame = rect(bounds);
        if (GetWindowRect(window, &bounds))
            outer = rect(bounds);
    }
    const auto box = automatic::client_box(client, screen, item_w, item_h, frame, outer);
    if (!box)
        throw automatic::CaptureError("Unverified item bounds", item_w, item_h,
            uint32_t(extent->w), uint32_t(extent->h));
    return *box;
}

class AcquiredFrame {
public:
    explicit AcquiredFrame(IDXGIOutputDuplication* duplication) : duplication_(duplication) {}
    ~AcquiredFrame()
    {
        if (duplication_)
            duplication_->ReleaseFrame();
    }
    HRESULT release()
    {
        IDXGIOutputDuplication* duplication = duplication_;
        duplication_ = nullptr;
        return duplication->ReleaseFrame();
    }
    AcquiredFrame(const AcquiredFrame&) = delete;
    AcquiredFrame& operator=(const AcquiredFrame&) = delete;

private:
    IDXGIOutputDuplication* duplication_;
};

class MappedBuffer {
public:
    MappedBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer)
        : context_(context), buffer_(buffer) {}
    ~MappedBuffer() { context_->Unmap(buffer_, 0); }
    MappedBuffer(const MappedBuffer&) = delete;
    MappedBuffer& operator=(const MappedBuffer&) = delete;

private:
    ID3D11DeviceContext* context_;
    ID3D11Buffer* buffer_;
};

struct Params {
    uint32_t width;
    uint32_t height;
    uint32_t blocks;
    uint32_t reserved;
};
static_assert(sizeof(Params) == 16);

// Build 35. Tells captures apart without any diagnostics.
std::atomic<uint64_t> capture_ids{0};

constexpr std::size_t kRingSize = 4;
static_assert(kRingSize == fr::perf::FrameSource::ring);

} // namespace

struct Capture::Impl {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t blocks = 0;
    uint32_t bytes = 0;
    uint32_t rows = 0; // rows of blocks or tiles
    bool hdr = false;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // source image format (desktop or window pool)
    HMONITOR monitor = nullptr;

    ComPtr<IDXGIOutput5> output;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11ComputeShader> shader;

    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<ID3D11Texture2D> source;
    ComPtr<ID3D11ShaderResourceView> sourceView;
    ComPtr<ID3D11Buffer> packed;
    ComPtr<ID3D11UnorderedAccessView> packedView;
    ComPtr<ID3D11Buffer> params;
    std::array<ComPtr<ID3D11Buffer>, kRingSize> staging;
    std::size_t oldest = 0;
    std::size_t pending = 0;
    fr::readback::Pass pass;
    // Build 35. Facts of the last next() and of the wait after it.
    const uint64_t id = capture_ids.fetch_add(1, std::memory_order_relaxed) + 1;
    fr::early::Work work;
    bool earlySubmitted = false;
    bool ready = false;
    bool probePacked=false, probeSeen=false;
    bool submittedAny = false;
    fr::perf::GpuProfile gpu;

    // Window capture (Windows.Graphics.Capture); window is null for the desktop.
    HWND window = nullptr;
    // WGC owns the complete item. The shader and wire only see the client.
    winrt::Windows::Graphics::SizeInt32 itemSize{};
    automatic::Box clientBox{};
    wdx::Direct3D11::IDirect3DDevice winrtDevice{nullptr};
    wgc::GraphicsCaptureItem item{nullptr};
    wgc::Direct3D11CaptureFramePool pool{nullptr};
    wgc::GraphicsCaptureSession session{nullptr};
    winrt::event_token closedToken{};
    // Shared with the Closed handler, which may run on any thread.
    std::shared_ptr<std::atomic<bool>> closed = std::make_shared<std::atomic<bool>>(false);
    // AC-031. A late callback owns only its own signal, never the driver,
    // GPU context, pool, or stats. A new capture gets a different signal.
    struct Signal {
        HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        std::atomic<uint64_t> arrivals{0};
        fr::trial::Arrivals gaps;
        fr::perf::WgcObserver observer;
        ~Signal() { if (event) CloseHandle(event); }
    };
    std::shared_ptr<Signal> signal;
    winrt::event_token arrivedToken{};
    fr::capture::Latest<wgc::Direct3D11CaptureFrame> candidate;
    std::exception_ptr preparationError;
    uint64_t previousTime=0, emptyRun=0;
    fr::trial::Config trialConfig{};
    uint64_t heldSince=0;
    uint64_t sourceId=0;
    std::array<uint64_t,kRingSize> slotIds{};
    bool dirty = false; // source holds a window image not yet submitted
    // AC-077. Only observes. Inactive for the desktop, probes and normal runs.
    fr::perf::FrameSource frames;
    // Build 28. Active only for WGC with --gpu-trace. The fence is also null in
    // the baseline arm and where it is unavailable.
    fr::perf::GpuJobs jobs;
    std::unique_ptr<fr::perf::FenceObserver> fence;

    Impl()
    {
        const DpiScope dpi;
        ComPtr<IDXGIAdapter1> adapter;
        const DXGI_OUTPUT_DESC1 desc = find_primary(adapter, output);

        if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
            desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
            throw std::runtime_error(
                "Primary display is rotated; set its orientation to Landscape in Windows display settings");
        if (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
            hdr = true;
        else if (desc.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
            throw std::runtime_error("Primary display color space is neither HDR10 nor standard SDR");
        format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        monitor = desc.Monitor;

        const LONG w = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
        const LONG h = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
        if (w <= 0 || h <= 0 || w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            throw std::runtime_error("Primary display has unsupported dimensions");
        width = static_cast<uint32_t>(w);
        height = static_cast<uint32_t>(h);

        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1,
                  D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, context.GetAddressOf()),
            "D3D11 device creation failed on the primary display adapter");
    }

    explicit Impl(HWND target) : window(target)
    {
        if (fr::trial::probe==fr::trial::Probe::off && fr::perf::tracing_ticks()) frames.begin();
        const DpiScope dpi;
        if (!window)
            throw automatic::CaptureError("Window handle is null");
        if (!winrt_call("Window capture support query failed",
                [] { return wgc::GraphicsCaptureSession::IsSupported(); }))
            throw automatic::CaptureError("Window capture is not supported on this system");

        // Color space of the window's monitor decides HDR; no desktop fallback.
        monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
        if (!monitor || monitor != MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY))
            throw automatic::CaptureError("Window is not on the primary display");
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<IDXGIOutput5> unused;
        const DXGI_OUTPUT_DESC1 desc =
            find_output(monitor, adapter, unused, "No DXGI output found for the window's display");
        if (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
            hdr = true;
        else if (desc.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
            throw automatic::CaptureError("Window display color space is neither HDR10 nor standard SDR");
        format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;

        // WGC requires BGRA support on the device.
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                  D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1, D3D11_SDK_VERSION,
                  device.GetAddressOf(), nullptr, context.GetAddressOf()),
            "D3D11 device creation failed on the window display adapter");

        ComPtr<IDXGIDevice> dxgiDevice;
        check(device.As(&dxgiDevice), "D3D11 device has no DXGI interface");
        winrt::com_ptr<::IInspectable> inspectable;
        check(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put()),
            "Wrapping the D3D11 device for window capture failed");
        winrtDevice = winrt_call("Wrapping the D3D11 device for window capture failed",
            [&] { return inspectable.as<wdx::Direct3D11::IDirect3DDevice>(); });

        const auto interop = winrt_call("Window capture interop is unavailable", [] {
            return winrt::get_activation_factory<wgc::GraphicsCaptureItem,
                IGraphicsCaptureItemInterop>();
        });
        const winrt::guid iid = winrt::guid_of<wgc::IGraphicsCaptureItem>();
        static_assert(sizeof(winrt::guid) == sizeof(IID));
        check(interop->CreateForWindow(window, reinterpret_cast<const IID&>(iid),
                  winrt::put_abi(item)),
            "Creating the window capture item failed");
        if (!item)
            throw automatic::CaptureError("Creating the window capture item failed");

        const winrt::Windows::Graphics::SizeInt32 size =
            winrt_call("Querying the window capture size failed", [&] { return item.Size(); });
        if (size.Width <= 0 || size.Height <= 0 ||
            size.Width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            size.Height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            throw automatic::CaptureError("Window has unsupported dimensions");
        itemSize = size;
        clientBox = measure_client(window, monitor, size.Width, size.Height);
        width = clientBox.width();
        height = clientBox.height();

        // Last step, so a throw above never leaves a registered handler.
        const std::shared_ptr<std::atomic<bool>> flag = closed;
        closedToken = winrt_call("Watching the window capture item failed", [&] {
            return item.Closed([flag](const wgc::GraphicsCaptureItem&,
                                   const winrt::Windows::Foundation::IInspectable&) {
                flag->store(true, std::memory_order_release);
            });
        });
    }

    ~Impl()
    {
        close_window_session();
        close_gpu_trace();
        if (item && closedToken.value != 0) {
            try {
                item.Closed(closedToken);
            } catch (...) {
            }
        }
    }

    void close_window_session() noexcept
    {
        if (pool && signal) {
            try { pool.FrameArrived(arrivedToken); } catch (...) {}
        }
        signal.reset();
        candidate.clear();
        if (session) {
            try {
                session.Close();
            } catch (...) {
            }
            session=nullptr;
        }
        if (pool) {
            try {
                pool.Close();
            } catch (...) {
            }
            pool=nullptr;
        }
    }

    // Build 28. A failure here only leaves the diagnosis incomplete.
    void open_gpu_trace() noexcept
    {
        using fr::trial::GpuTrace;
        const auto arm = fr::trial::gpu_trace;
        if (!window || arm == GpuTrace::off || !fr::perf::tracing_gpu()) return;
        auto state = fr::perf::absent, error = fr::perf::absent;
        if (arm == GpuTrace::fence) {
            fr::perf::FenceState opened{};
            HRESULT hr = S_OK;
            fence = fr::perf::FenceObserver::open(device.Get(), context.Get(), opened, hr);
            state = fr::perf::cell(opened);
            if (FAILED(hr)) error = fr::perf::error_cell(hr);
        }
        jobs.open(fr::perf::enqueue_gpu, arm, frames.current(), state, error);
    }

    // Ends every open job once. Waits neither for the GPU nor for the observer.
    void close_gpu_trace() noexcept
    {
        if (!jobs.active()) return;
        fr::perf::FenceTotals totals;
        if (fence)
            totals = fence->close([&](const fr::perf::FenceNote& note) { jobs.fence(note); });
        gpu.close([&](const fr::perf::GpuReading& reading) { jobs.sampled(reading); });
        jobs.close(oldest, pending, fence ? &totals : nullptr);
        fence.reset();
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    DXGI_COLOR_SPACE_TYPE expected_color_space() const
    {
        return hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                   : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }

    // Identity and geometry without the DXGI enumeration. Throws like
    // window_current().
    bool window_placed() const
    {
        const DpiScope dpi;
        if (monitor != MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY)) return false;
        if (closed->load(std::memory_order_acquire) || !IsWindow(window))
            return false;
        const auto size = winrt_call("Rechecking window size failed", [&] { return item.Size(); });
        if (size.Width != itemSize.Width || size.Height != itemSize.Height)
            throw automatic::CaptureError("Rechecked size", size.Width, size.Height,
                uint32_t(itemSize.Width), uint32_t(itemSize.Height));
        if (measure_client(window, monitor, size.Width, size.Height) != clientBox)
            throw automatic::CaptureError("Client offset changed");
        return MonitorFromWindow(window, MONITOR_DEFAULTTONULL) == monitor;
    }

    // Throws on query failure; source_current() turns that into false.
    bool window_current() const
    {
        const DpiScope dpi;
        if (!window_placed()) return false;
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<IDXGIOutput5> output5;
        const DXGI_OUTPUT_DESC1 desc =
            find_output(monitor, adapter, output5, "No DXGI output found for the window's display");
        return desc.ColorSpace == expected_color_space();
    }

    bool desktop_current() const
    {
        const DpiScope dpi;
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<IDXGIOutput5> output5;
        const DXGI_OUTPUT_DESC1 desc = find_primary(adapter, output5);
        const LONG w = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
        const LONG h = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
        return desc.Monitor == monitor && desc.ColorSpace == expected_color_space() &&
            (desc.Rotation == DXGI_MODE_ROTATION_IDENTITY ||
                desc.Rotation == DXGI_MODE_ROTATION_UNSPECIFIED) &&
            w == static_cast<LONG>(width) && h == static_cast<LONG>(height);
    }

    bool source_current() const noexcept
    {
        try {
            return window ? window_current() : desktop_current();
        } catch (...) {
            return false;
        }
    }

    void select_mode(bool packed420)
    {
        ID3DBlob* code = nullptr;
        if (hdr)
            code = packed420 ? cached_shader<true, true>() : cached_shader<true, false>();
        else
            code = packed420 ? cached_shader<false, true>() : cached_shader<false, false>();
        check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                  nullptr, shader.ReleaseAndGetAddressOf()),
            "CreateComputeShader failed");

        // At most about 716 MB for v210 and 503 MB for 4:2:0, fits uint32_t.
        blocks = packed420 ? (width + 15) / 16 : (width + 5) / 6;
        rows = packed420 ? height / 2 : height;
        bytes = blocks * rows * (packed420 ? 60u : 16u);
    }

    void set_packed420(bool enabled)
    {
        if (ready)
            throw std::runtime_error("set_packed420 must be called before the first next()");
        if (enabled && height % 2 != 0)
            throw std::runtime_error("Packed 4:2:0 capture requires an even display height");
        if (fr::trial::probe!=fr::trial::Probe::off) probePacked=enabled;
        else select_mode(enabled);
    }

    // Uses a new factory each time, since an old one reports stale color spaces.
    static DXGI_OUTPUT_DESC1 find_primary(
        ComPtr<IDXGIAdapter1>& foundAdapter, ComPtr<IDXGIOutput5>& foundOutput)
    {
        return find_output(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), foundAdapter,
            foundOutput, "No DXGI output found for the primary display");
    }

    static DXGI_OUTPUT_DESC1 find_output(HMONITOR target, ComPtr<IDXGIAdapter1>& foundAdapter,
        ComPtr<IDXGIOutput5>& foundOutput, const char* notFound)
    {
        if (!target)
            throw std::runtime_error(notFound);
        ComPtr<IDXGIFactory1> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())),
            "CreateDXGIFactory1 failed");

        for (UINT a = 0;; ++a) {
            ComPtr<IDXGIAdapter1> adapter;
            HRESULT hr = factory->EnumAdapters1(a, adapter.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            check(hr, "EnumAdapters1 failed");
            for (UINT o = 0;; ++o) {
                ComPtr<IDXGIOutput> candidate;
                hr = adapter->EnumOutputs(o, candidate.GetAddressOf());
                if (hr == DXGI_ERROR_NOT_FOUND || hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
                    break;
                check(hr, "EnumOutputs failed");
                DXGI_OUTPUT_DESC desc{};
                check(candidate->GetDesc(&desc), "IDXGIOutput::GetDesc failed");
                if (desc.AttachedToDesktop && desc.Monitor == target) {
                    check(candidate.As(&foundOutput), "DXGI 1.5 output interface is unavailable");
                    ComPtr<IDXGIOutput6> output6;
                    check(candidate.As(&output6), "DXGI 1.6 output interface is unavailable");
                    DXGI_OUTPUT_DESC1 desc1{};
                    check(output6->GetDesc1(&desc1), "IDXGIOutput6::GetDesc1 failed");
                    foundAdapter = adapter;
                    return desc1;
                }
            }
        }
        throw std::runtime_error(notFound);
    }

    void check_gpu(HRESULT hr, automatic::Label what) const
    {
        if (SUCCEEDED(hr))
            return;
        if (hr == DXGI_ERROR_ACCESS_LOST)
            fail("Desktop duplication access lost; recreate the capture", hr);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            fail("GPU device removed or reset; recreate the capture",
                device->GetDeviceRemovedReason());
        if (!window)
            throw automatic::desktop_error(what, static_cast<uint32_t>(hr));
        fail(what, hr);
    }

    void initialize()
    {
        if (window)
            start_window();
        else
            start_duplication();
        create_resources();
        open_gpu_trace();
        ready = true;
    }

    void start_window()
    {
        trialConfig = fr::trial::start(fr::trial::requested,
            [this](auto mode, auto& config) { return open_window_session(mode, config); },
            [this]() noexcept {
                close_window_session();
                // A failed trial can have registered its callback. A fallback
                // pool must never inherit the discarded pool's trace id.
                if (fr::perf::wgc_active) frames.begin();
            });

        if (!window_current())
            throw automatic::CaptureError("Window or display changed at capture start");
    }

    fr::trial::Status open_window_session(fr::trial::Mode mode, fr::trial::Config& config)
    {
        const wdx::DirectXPixelFormat pixel = hdr ? wdx::DirectXPixelFormat::R16G16B16A16Float
                                                  : wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized;
        pool = winrt_call("Creating the window frame pool failed", [&] {
            return wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDevice, pixel, static_cast<int32_t>(config.pool), itemSize);
        });
        try {
            auto notify=std::make_shared<Signal>();
            if (notify->event) {
                if (const auto* row=fr::perf::wgc_active)
                    notify->observer={fr::perf::wgc_channel(),row->stream,fr::perf::cell(frames.current())};
                const bool measure=fr::perf::enabled();
                arrivedToken=pool.FrameArrived([notify,measure](const auto&, const auto&) noexcept {
                    notify->observer.arrived(fr::qpc_ns,[&]() noexcept {
                        if (measure) notify->gaps.add(fr::perf::clock_ns());
                        if (!notify->arrivals.fetch_add(1,std::memory_order_relaxed))
                            SetEvent(notify->event);
                    });
                });
                signal=std::move(notify);
            }
        } catch (...) {
            // The final nonblocking poll works even without notifications.
        }
        session = winrt_call("Creating the window capture session failed",
            [&] { return pool.CreateCaptureSession(item); });
        const auto wanted=fr::trial::requested_interval(mode);
        if (wanted || fr::perf::enabled()) {
            const auto state=configure_interval(session, wanted, config);
            if (wanted && state!=fr::trial::Status::applied) return state;
        }
        winrt_call("Starting the window capture session failed", [&] { session.StartCapture(); });
        return fr::trial::Status::applied;
    }

    void start_duplication()
    {
        const DpiScope dpi;
        check_gpu(output->DuplicateOutput1(device.Get(), 0, 1, &format,
                      duplication.ReleaseAndGetAddressOf()),
            hdr ? automatic::Label("DuplicateOutput1 with FP16 format failed")
                : automatic::Label("DuplicateOutput1 with BGRA8 format failed"));

        // DXGI converts to the requested format, so an HDR toggle since
        // construction would go unnoticed. Later ones lose duplication access.
        ComPtr<IDXGIAdapter1> currentAdapter;
        ComPtr<IDXGIOutput5> currentOutput;
        const DXGI_OUTPUT_DESC1 current = find_primary(currentAdapter, currentOutput);
        const DXGI_COLOR_SPACE_TYPE expected = hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                                                   : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (current.Monitor != monitor || current.ColorSpace != expected)
            throw std::runtime_error(
                "Primary display or its HDR mode changed before capture started; recreate the capture");

        DXGI_OUTDUPL_DESC dupl{};
        duplication->GetDesc(&dupl);
        if (dupl.ModeDesc.Width != width || dupl.ModeDesc.Height != height)
            throw std::runtime_error("Display mode changed before capture started; recreate the capture");
        if (dupl.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
            dupl.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
            throw std::runtime_error("Primary display was rotated before capture started");
    }

    // Per-frame GPU resources shared by both sources; sized from width/height.
    void create_resources()
    {
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width = width;
        texture.Height = height;
        texture.MipLevels = 1;
        texture.ArraySize = 1;
        texture.Format = format;
        texture.SampleDesc.Count = 1;
        texture.Usage = D3D11_USAGE_DEFAULT;
        texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        check_gpu(device->CreateTexture2D(&texture, nullptr, source.ReleaseAndGetAddressOf()),
            "Creating the source texture failed");
        check_gpu(device->CreateShaderResourceView(source.Get(), nullptr,
                      sourceView.ReleaseAndGetAddressOf()),
            "Creating the source view failed");

        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = bytes;
        buffer.Usage = D3D11_USAGE_DEFAULT;
        buffer.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        buffer.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        check_gpu(device->CreateBuffer(&buffer, nullptr, packed.ReleaseAndGetAddressOf()),
            "Creating the v210 buffer failed");

        D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        view.Buffer.NumElements = bytes / 4;
        view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        check_gpu(device->CreateUnorderedAccessView(packed.Get(), &view,
                      packedView.ReleaseAndGetAddressOf()),
            "Creating the v210 view failed");

        D3D11_BUFFER_DESC readback{};
        readback.ByteWidth = bytes;
        readback.Usage = D3D11_USAGE_STAGING;
        readback.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& slot : staging)
            check_gpu(device->CreateBuffer(&readback, nullptr, slot.ReleaseAndGetAddressOf()),
                "Creating a readback buffer failed");

        const Params values{width, height, blocks, 0};
        D3D11_BUFFER_DESC constants{};
        constants.ByteWidth = sizeof(values);
        constants.Usage = D3D11_USAGE_IMMUTABLE;
        constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA initial{};
        initial.pSysMem = &values;
        check_gpu(device->CreateBuffer(&constants, &initial, params.ReleaseAndGetAddressOf()),
            "Creating the shader constants failed");
    }

    void copy_source(ID3D11Texture2D* texture, const D3D11_BOX* box)
    {
        auto* stats = fr::perf::active;
        auto sample = fr::perf::SampleState::unavailable;
        if (stats) sample = gpu.begin_copy(context.Get(), *stats, pending < kRingSize);
        if (jobs.active()) jobs.copying(fr::qpc_ns(), sample);
        context->CopySubresourceRegion(source.Get(), 0, 0, 0, 0, texture, 0, box);
        if (stats) gpu.stamp(context.Get(), 1);
    }

    // Copies a new desktop image, if any, so the frame can be released at once.
    bool acquire()
    {
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> resource;
        const HRESULT hr = duplication->AcquireNextFrame(0, &info, resource.GetAddressOf());
        if (hr == DXGI_ERROR_WAIT_TIMEOUT)
            return false;
        check_gpu(hr, "AcquireNextFrame failed");
        AcquiredFrame frame(duplication.Get());

        // A zero present time means only the pointer changed. Accept the very
        // first image regardless, so a static desktop still produces a frame.
        const bool fresh = info.LastPresentTime.QuadPart != 0 || !submittedAny;
        if (fresh) {
            ComPtr<ID3D11Texture2D> texture;
            check_gpu(resource.As(&texture), "Captured resource is not a D3D11 texture");
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (desc.Format != format)
                throw std::runtime_error(hdr
                        ? "Captured frame is not FP16; recreate the capture"
                        : "Captured frame is not BGRA8; recreate the capture");
            if (desc.Width != width || desc.Height != height || desc.SampleDesc.Count != 1)
                throw std::runtime_error("Captured frame dimensions changed; recreate the capture");
            copy_source(texture.Get(), nullptr);
        }
        resource.Reset();
        const HRESULT released = frame.release();
        if (FAILED(released) && fr::perf::active)
            gpu.finish(context.Get(), false);
        check_gpu(released, "ReleaseFrame failed");
        return fresh;
    }

    void drain_window(bool early)
    {
        frames.begin_drain(early);
        if (closed->load(std::memory_order_acquire))
            throw automatic::CaptureError("Captured window was closed; recreate the capture");
        // Reset before exchanging. An arrival concurrent with this drain
        // is either included here or leaves a signal for the next wait.
        uint64_t arrivals=0;
        if (signal) {
            ResetEvent(signal->event);
            arrivals=signal->arrivals.exchange(0,std::memory_order_relaxed);
        }
        frames.notifications(signal ? fr::perf::cell(arrivals) : fr::perf::unavailable);
        uint64_t count=0, replaced=0;
        auto take=[&] {
            auto next=winrt_call("Polling the window frame pool failed", [&] { return pool.TryGetNextFrame(); });
            return next;
        };
        if (fr::trial::probe==fr::trial::Probe::wgc) {
            count=fr::trial::drain_probe(take,[&](auto frame) {
                const FrameGuard guard(std::move(frame));
                const auto size=winrt_call("Reading probe frame size failed",
                    [&] { return guard.get().ContentSize(); });
                if (size.Width!=itemSize.Width || size.Height!=itemSize.Height)
                    throw automatic::CaptureError("Probe target resized");
            });
            probeSeen=probeSeen || count!=0;
        } else {
            fr::perf::observe_drain(early,fr::qpc_ns,[&] {
                candidate.drain([&] {
                    auto next=take();
                    if (next && fr::perf::active) heldSince=fr::perf::clock_ns();
                    if (next) frames.dequeued();
                    return next;
                },count,replaced);
            });
        }
        frames.end_drain(count==8);
        if (auto* stats=fr::perf::active) {
            stats->config=trialConfig;
            if (signal) signal->gaps.drain(stats->callback_intervals);
            stats->arrivals+=arrivals;
            stats->notification_polls+=signal ? 1 : 0;
            stats->dequeued+=count;
            stats->superseded+=replaced;
            stats->empty_polls+=count==0;
            stats->early_polls+=early;
            stats->early_hits+=early && count!=0;
            stats->drain_limit+=count==8;
        }
    }

    void prepare_window() noexcept
    {
        if (!ready || !signal || preparationError) return;
        try { drain_window(true); }
        catch (...) {
            candidate.clear();
            frames.clear_held();
            // Report through the same blocked/retry path as a tick poll.
            preparationError=std::current_exception();
        }
    }

    // AC-032. SystemRelativeTime is a QPC timestamp in 100 ns units.
    // Instrumentation failure must never invalidate the actual frame.
    void measure_frame(const wgc::Direct3D11CaptureFrame& frame, fr::perf::Bucket& stats) noexcept
    {
        try {
            const auto raw=frame.SystemRelativeTime().count();
            LARGE_INTEGER q{}, f{};
            if (QueryPerformanceFrequency(&f) && f.QuadPart>0 && QueryPerformanceCounter(&q) && q.QuadPart>=0) {
                const auto freq=uint64_t(f.QuadPart);
                const auto counter=uint64_t(q.QuadPart);
                const auto ns=counter/freq*1'000'000'000+(counter%freq)*1'000'000'000/freq;
                stats.observe_stamp(raw,ns,previousTime);
                frames.stamp(raw,ns);
                return;
            } else ++stats.clock_error;
        } catch (...) { ++stats.stamp_error; }
        previousTime=0;
        ++stats.timestamp_missing;
    }

    bool acquire_window()
    {
        if (preparationError) std::rethrow_exception(preparationError);
        drain_window(false);
        const FrameGuard guard(candidate.take());
        frames.take();
        if (!guard.get()) {
            if (auto* stats=fr::perf::active) {
                ++stats->empty_ticks;
                stats->empty_run_max=(std::max)(stats->empty_run_max,++emptyRun);
            }
            return false;
        }
        note_taken(guard.get());
        const auto texture = frame_texture(guard.get());
        copy_client(texture.Get());
        return true;
    }

    // Diagnostics of a frame that left the candidate.
    void note_taken(const wgc::Direct3D11CaptureFrame& frame) noexcept
    {
        emptyRun=0;
        if (auto* stats=fr::perf::active) {
            if (heldSince) stats->held.add(fr::perf::clock_ns()-heldSince);
            heldSince=0;
            measure_frame(frame,*stats);
        }
    }

    // Throws unless the frame has exactly the expected content and format.
    ComPtr<ID3D11Texture2D> frame_texture(const wgc::Direct3D11CaptureFrame& frame) const
    {
        const winrt::Windows::Graphics::SizeInt32 content = winrt_call(
            "Reading the window frame failed", [&] { return frame.ContentSize(); });
        if (content.Width != itemSize.Width || content.Height != itemSize.Height)
            throw automatic::CaptureError("Frame size", content.Width, content.Height,
                uint32_t(itemSize.Width), uint32_t(itemSize.Height));

        const auto access = winrt_call("Reading the window frame failed", [&] {
            return frame
                .Surface()
                .as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        });
        ComPtr<ID3D11Texture2D> texture;
        check_gpu(access->GetInterface(IID_PPV_ARGS(texture.GetAddressOf())),
            "Captured window surface is not a D3D11 texture");
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        if (desc.Format != format)
            throw automatic::CaptureError("Window texture format mismatch");
        if (desc.SampleDesc.Count != 1)
            throw automatic::CaptureError("Unexpected multisampled window texture");
        if (!clientBox.fits(content.Width, content.Height, desc.Width, desc.Height))
            throw automatic::CaptureError("Texture size", desc.Width, desc.Height,
                clientBox.right, clientBox.bottom);

        // A style change can move the client even if the item size stays
        // constant. Invalidate the old readbacks instead of shifting the crop.
        if ((width != uint32_t(content.Width) || height != uint32_t(content.Height)) &&
            measure_client(window, monitor, content.Width, content.Height) != clientBox)
            throw automatic::CaptureError("Client offset changed");
        return texture;
    }

    void copy_client(ID3D11Texture2D* texture)
    {
        const D3D11_BOX box{clientBox.left, clientBox.top, 0, clientBox.right, clientBox.bottom, 1};
        copy_source(texture, &box);
        frames.copied();
    }

    // Build 35. No poll, wait or readback, and only the flush of submit().
    // A short deadline preserves the candidate. Never carry an invalid
    // frame or a source check failure into the regular drain.
    fr::early::Skip submit_early(const fr::early::Gate& gate) noexcept
    {
        using fr::early::Skip;
        if (!ready || !window || preparationError || fr::trial::probe!=fr::trial::Probe::off)
            return Skip::unavailable;
        if (!candidate.peek()) return Skip::no_frame;
        if (pending || dirty) return Skip::pending;
        try {
            if (!window_placed()) throw automatic::CaptureError("Window changed");
        } catch (...) {
            candidate.clear();
            frames.clear_held();
            preparationError=std::current_exception();
            return Skip::source;
        }
        bool taken=false;
        try {
            auto texture=frame_texture(candidate.peek());
            if (const auto skip=gate(); skip!=Skip::none) {
                if (skip!=Skip::late) {
                    candidate.clear();
                    frames.clear_held();
                }
                return skip;
            }

            auto* stats=fr::perf::active;
            const auto start=stats ? fr::perf::clock_ns() : 0;
            taken=true;
            earlySubmitted=true;
            frames.begin_pre();
            {
                // Back to the pool before the submission, as in a regular tick.
                const FrameGuard guard(candidate.take());
                frames.take();
                copy_client(texture.Get());
                note_taken(guard.get());
                texture.Reset();
            }
            if (stats) {
                stats->acquire.add(fr::perf::clock_ns()-start);
                ++stats->acquired;
                ++sourceId;
            }
            submit();
            frames.end_pre();
            return Skip::none;
        } catch (...) {
            // Never continue with a half finished submission. The next poll
            // rethrows this and the capture is discarded as usual.
            if (taken) {
                frames.end_pre();
                gpu.finish(context.Get(),false);
            } else {
                candidate.clear();
                frames.clear_held();
            }
            preparationError=std::current_exception();
            return Skip::invalid;
        }
    }

    fr::early::Work early_work() const noexcept
    {
        auto result=work;
        result.dirty=dirty;
        result.pending=pending;
        return result;
    }

    bool acquire_source()
    {
        auto* stats = fr::perf::active;
        const auto start = stats ? fr::perf::clock_ns() : 0;
        const bool fresh = window ? acquire_window() : acquire();
        if (stats) {
            stats->acquire.add(fr::perf::clock_ns() - start);
            if (fresh) {
                ++stats->acquired;
                ++sourceId;
            }
        }
        return fresh;
    }

    void submit()
    {
        auto* stats = fr::perf::active;
        const auto start = stats ? fr::perf::clock_ns() : 0;
        const bool traced = jobs.active();
        const auto stamp = [traced](fr::perf::Cell& at) noexcept {
            if (traced) at = fr::perf::cell(fr::qpc_ns());
        };
        fr::perf::GpuSubmission job;
        if (traced) job = jobs.start(fr::qpc_ns());
        ID3D11ShaderResourceView* srv = sourceView.Get();
        ID3D11UnorderedAccessView* uav = packedView.Get();
        ID3D11Buffer* constants = params.Get();
        context->CSSetShader(shader.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, &constants);
        context->CSSetShaderResources(0, 1, &srv);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        if (stats) gpu.stamp(context.Get(), 2);
        context->Dispatch((blocks + 7) / 8, (rows + 7) / 8, 1);
        if (stats) gpu.stamp(context.Get(), 3);

        srv = nullptr;
        uav = nullptr;
        context->CSSetShaderResources(0, 1, &srv);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

        if (stats) gpu.stamp(context.Get(), 4);
        stamp(job.readback_copy);
        context->CopyResource(staging[(oldest + pending) % kRingSize].Get(), packed.Get());
        if (stats) {
            gpu.stamp(context.Get(), 5);
            gpu.finish(context.Get(), true, job.job);
        }
        if (fence) fence->signal(job);
        stamp(job.flush);
        context->Flush(); // DO_NOT_WAIT polling does not guarantee submission
        stamp(job.flushed);
        if (fence) fence->watch(job);
        ++pending;
        submittedAny = true;
        frames.submitted((oldest + pending - 1) % kRingSize);
        if (stats) {
            slotIds[(oldest+pending-1)%kRingSize]=sourceId;
            stats->submit.add(fr::perf::clock_ns() - start);
            ++stats->submitted;
        }
        if (traced) {
            const auto slot = (oldest + pending - 1) % kRingSize;
            jobs.submitted(job, slot, frames.submitted_id(slot), pending);
            frames.job(job.job.id);
        }
    }

    // Delivers the newest finished slot among the oldest count and drops
    // anything older.
    bool collect(std::vector<uint8_t>& out, std::size_t count)
    {
        auto* stats = fr::perf::active;
        const bool traced = jobs.active();
        return fr::readback::collect_newest(oldest, pending, count, kRingSize,
            [&](std::size_t slot, std::size_t older) {
            ID3D11Buffer* buffer = staging[slot].Get();
            D3D11_MAPPED_SUBRESOURCE mapped{};
            frames.attempt();
            const auto mapStart = stats ? fr::perf::clock_ns() : 0;
            const auto mapBegin = traced ? fr::qpc_ns() : 0;
            const HRESULT hr =
                context->Map(buffer, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            const auto mapEnd = traced ? fr::qpc_ns() : 0;
            if (stats) stats->map.add(fr::perf::clock_ns() - mapStart);
            if (traced) {
                using fr::perf::MapOutcome;
                const bool busy = hr == DXGI_ERROR_WAS_STILL_DRAWING;
                jobs.mapped(slot, mapBegin, mapEnd,
                    busy ? MapOutcome::busy : FAILED(hr) ? MapOutcome::error : MapOutcome::success,
                    !busy && FAILED(hr) ? fr::perf::error_cell(hr) : fr::perf::absent);
            }
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                frames.busy();
                if (stats) ++stats->map_busy;
                return false;
            }
            check_gpu(hr, "Mapping a readback buffer failed");
            const MappedBuffer guard(context.Get(), buffer);
            out.resize(bytes);
            const auto copyStart = stats ? fr::perf::clock_ns() : 0;
            std::memcpy(out.data(), mapped.pData, bytes);
            if (stats) {
                stats->memcpy_time.add(fr::perf::clock_ns() - copyStart);
                stats->collected_id=slotIds[slot];
                ++stats->collected;
                stats->discarded += older; // Older staging slots superseded by this one.
            }
            frames.collected(oldest, older);
            jobs.collected(oldest, older);
            return true;
        });
    }

    // AC-073. No wait, acquisition, submission or flush. The slot submitted by
    // the preceding next() is never touched.
    bool retry_readback(std::vector<uint8_t>& out)
    {
        const auto count=pass.take();
        if (!window || fr::trial::probe!=fr::trial::Probe::off || out.empty() || !count)
            return false;
        frames.begin_pass(true);
        jobs.begin_pass(true);
        if (finish_retry(out,count)) return true;
        pass.retry_busy(count);
        return false;
    }

    // Build 33. Same limits as retry_readback(). Only the oldest slot is
    // offered, which is the one that the retry of this tick found busy.
    bool repeat_readback(std::vector<uint8_t>& out)
    {
        if (!pass.take_repeat()) return false;
        frames.begin_second();
        jobs.begin_second();
        return finish_retry(out,1);
    }

    bool finish_retry(std::vector<uint8_t>& out, std::size_t count)
    {
        const bool found=collect(out,count);
        frames.end_retry(pending);
        if (!found) return false;
        work.fresh=true;
        // The normal pass counted this tick as waiting. It now has a frame.
        if (auto* stats=fr::perf::active; stats && stats->gpu_wait_ticks) --stats->gpu_wait_ticks;
        return true;
    }

    bool next(std::vector<uint8_t>& out)
    {
        pass.begin();
        work={};
        work.early=std::exchange(earlySubmitted,false);
        frames.enter();
        // AC-041. Never enter desktop duplication or the copy/pack/readback
        // path in a probe, even when diagnostics are unavailable.
        if (fr::trial::probe!=fr::trial::Probe::off) {
            if (fr::trial::probe==fr::trial::Probe::wgc) {
                if (!window) throw automatic::CaptureError("Probe requires a fullscreen app");
                if (!ready) { start_window(); ready=true; }
                if (preparationError) std::rethrow_exception(preparationError);
                drain_window(false);
                if (!probeSeen) return false;
            }
            if (out.empty()) fr::trial::grey(out,probePacked,width,height);
            return true;
        }
        if (!ready) {
            if (!shader) select_mode(false);
            initialize();
        }
        jobs.enter();
        // Takes over what the observer has already seen. One atomic load.
        if (fence) fence->harvest([&](const fr::perf::FenceNote& note) { jobs.fence(note); });
        if (auto* stats = fr::perf::active) {
            gpu.poll(device.Get(), context.Get(), *stats, [&](const fr::perf::GpuReading& reading) {
                if (jobs.active()) jobs.sampled(reading, fr::perf::cell(fr::qpc_ns()));
            });
            if (pending == kRingSize) ++stats->ring_full;
        }
        bool submitted=false;
        frames.before(pending);
        if (window) {
            // WGC does not coalesce: a full pool stalls on stale frames, so
            // always drain and keep the newest image until the ring has room.
            // source is only submitted after a full content-sized copy.
            if (acquire_source())
                dirty = work.copied = true;
            else
                work.empty = true;
            if (dirty && pending < kRingSize) {
                submit();
                submitted = true;
                dirty = false;
            }
        } else if (pending < kRingSize && acquire_source()) {
            // With the ring full, leave the desktop frame queued; DXGI coalesces
            // updates, so a later call still gets the latest image.
            submit();
            submitted = true;
        }
        frames.begin_pass(false);
        jobs.begin_pass(false);
        const bool fresh=collect(out,pending);
        work.submitted=submitted;
        work.fresh=fresh;
        // AC-080. Independent of diagnostics.
        const auto missedAt=!fresh && fr::readback::requested ? fr::qpc_ns() : 0;
        pass.finish(fresh,pending,submitted,missedAt);
        frames.end_normal(pending);
        if (auto* stats=fr::perf::active) {
            if (!fresh && pending) ++stats->gpu_wait_ticks;
            if (dirty) ++stats->submit_wait_ticks;
        }
        return fresh;
    }
};

Capture::Capture() : impl_(std::make_unique<Impl>()) {}
Capture::Capture(void* window)
{
    if (!window)
        throw std::runtime_error("Window handle is null");
    // The no-capture control needs display metadata only, no capture item.
    if (fr::trial::probe==fr::trial::Probe::none) impl_=std::make_unique<Impl>();
    else impl_ = std::make_unique<Impl>(static_cast<HWND>(window));
}
Capture::~Capture() = default;
void* Capture::arrival_event() const noexcept {
    return impl_->signal ? impl_->signal->event : nullptr;
}
uint64_t Capture::trace_generation() const noexcept { return impl_->frames.current(); }
void Capture::prepare_window() noexcept { impl_->prepare_window(); }
uint64_t Capture::capture_id() const noexcept { return impl_->id; }
bool Capture::holds_frame() const noexcept { return bool(impl_->candidate.peek()); }
fr::early::Work Capture::early_work() const noexcept { return impl_->early_work(); }
fr::early::Skip Capture::submit_early(const fr::early::Gate& gate) noexcept { return impl_->submit_early(gate); }

uint32_t Capture::width() const { return impl_->width; }
uint32_t Capture::height() const { return impl_->height; }
bool Capture::hdr() const { return impl_->hdr; }
void Capture::set_packed420(bool enabled) { impl_->set_packed420(enabled); }
bool Capture::next(std::vector<uint8_t>& out) { return impl_->next(out); }
const fr::readback::Pass& Capture::readback_pass() const noexcept { return impl_->pass; }
bool Capture::retry_readback(std::vector<uint8_t>& out) { return impl_->retry_readback(out); }
bool Capture::repeat_readback(std::vector<uint8_t>& out) { return impl_->repeat_readback(out); }
bool Capture::source_current() const { return impl_->source_current(); }

void check_shader()
{
    if (!fr::perf::GpuProfile::check_timing())
        throw std::runtime_error("GPU timing validation failed");
    for (const bool hdr : {false, true})
        for (const bool packed420 : {false, true})
            compile_shader(hdr, packed420);
}
