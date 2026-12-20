#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "capture.hpp"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")

using Microsoft::WRL::ComPtr;

namespace {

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

[[noreturn]] void fail(const char* what, HRESULT hr)
{
    char code[32];
    std::snprintf(code, sizeof(code), " (HRESULT 0x%08lX)", static_cast<unsigned long>(hr));
    throw std::runtime_error(std::string(what) + code);
}

void check(HRESULT hr, const char* what)
{
    if (FAILED(hr))
        fail(what, hr);
}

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
        fail(message.c_str(), hr);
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

constexpr std::size_t kRingSize = 4;

} // namespace

struct Capture::Impl {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t blocks = 0;
    uint32_t bytes = 0;
    uint32_t rows = 0; // rows of blocks or tiles
    bool hdr = false;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // desktop image format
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
    bool ready = false;
    bool submittedAny = false;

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
        select_mode(enabled);
    }

    // Uses a new factory each time, since an old one reports stale color spaces.
    static DXGI_OUTPUT_DESC1 find_primary(
        ComPtr<IDXGIAdapter1>& foundAdapter, ComPtr<IDXGIOutput5>& foundOutput)
    {
        const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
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
                if (desc.AttachedToDesktop && desc.Monitor == primary) {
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
        throw std::runtime_error("No DXGI output found for the primary display");
    }

    void check_gpu(HRESULT hr, const char* what) const
    {
        if (SUCCEEDED(hr))
            return;
        if (hr == DXGI_ERROR_ACCESS_LOST)
            fail("Desktop duplication access lost; recreate the capture", hr);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            fail("GPU device removed or reset; recreate the capture",
                device->GetDeviceRemovedReason());
        fail(what, hr);
    }

    void initialize()
    {
        const DpiScope dpi;
        check_gpu(output->DuplicateOutput1(device.Get(), 0, 1, &format,
                      duplication.ReleaseAndGetAddressOf()),
            hdr ? "DuplicateOutput1 with FP16 format failed"
                : "DuplicateOutput1 with BGRA8 format failed");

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
        ready = true;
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
            context->CopySubresourceRegion(source.Get(), 0, 0, 0, 0, texture.Get(), 0, nullptr);
        }
        resource.Reset();
        check_gpu(frame.release(), "ReleaseFrame failed");
        return fresh;
    }

    void submit()
    {
        ID3D11ShaderResourceView* srv = sourceView.Get();
        ID3D11UnorderedAccessView* uav = packedView.Get();
        ID3D11Buffer* constants = params.Get();
        context->CSSetShader(shader.Get(), nullptr, 0);
        context->CSSetConstantBuffers(0, 1, &constants);
        context->CSSetShaderResources(0, 1, &srv);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context->Dispatch((blocks + 7) / 8, (rows + 7) / 8, 1);

        srv = nullptr;
        uav = nullptr;
        context->CSSetShaderResources(0, 1, &srv);
        context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

        context->CopyResource(staging[(oldest + pending) % kRingSize].Get(), packed.Get());
        context->Flush(); // DO_NOT_WAIT polling does not guarantee submission
        ++pending;
        submittedAny = true;
    }

    // Delivers the newest finished slot and drops anything older.
    bool collect(std::vector<uint8_t>& out)
    {
        for (std::size_t i = pending; i-- > 0;) {
            ID3D11Buffer* buffer = staging[(oldest + i) % kRingSize].Get();
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr =
                context->Map(buffer, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                continue;
            check_gpu(hr, "Mapping a readback buffer failed");
            const MappedBuffer guard(context.Get(), buffer);
            out.resize(bytes);
            std::memcpy(out.data(), mapped.pData, bytes);
            oldest = (oldest + i + 1) % kRingSize;
            pending -= i + 1;
            return true;
        }
        return false;
    }

    bool next(std::vector<uint8_t>& out)
    {
        if (!ready) {
            if (!shader) select_mode(false);
            initialize();
        }
        // With the ring full, leave the desktop frame queued; DXGI coalesces
        // updates, so a later call still gets the latest image.
        if (pending < kRingSize && acquire())
            submit();
        return collect(out);
    }
};

Capture::Capture() : impl_(std::make_unique<Impl>()) {}
Capture::~Capture() = default;

uint32_t Capture::width() const { return impl_->width; }
uint32_t Capture::height() const { return impl_->height; }
bool Capture::hdr() const { return impl_->hdr; }
void Capture::set_packed420(bool enabled) { impl_->set_packed420(enabled); }
bool Capture::next(std::vector<uint8_t>& out) { return impl_->next(out); }

void check_shader()
{
    for (const bool hdr : {false, true})
        for (const bool packed420 : {false, true})
            compile_shader(hdr, packed420);
}
