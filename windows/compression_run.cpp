// Build 42. Offline GPU harness of the compression test. It renders synthetic
// frames, never captures, never uses the network and passes only numbers on.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000006
#endif

#include <windows.h>
#include <objbase.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <dxcore_interface.h>
#include <wrl/client.h>

#include "compression_run.hpp"
#include "compression_hevc.hpp"
#include "compression_vpl.hpp"
#include "compression_pixels.hpp"
#include <sstream>
#include <locale>
#include "pack_shader.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "ole32.lib")

namespace fr41 {
void consume_raw(const void* data);
namespace {

using Microsoft::WRL::ComPtr;

constexpr long long limit_us = 500'000; // Any wait, and the lag behind the schedule.
constexpr unsigned readback_slots = 4;
constexpr unsigned v210_blocks = frame_width / 6;
constexpr unsigned v210_bytes = v210_blocks * 16 * frame_height;
static_assert(frame_width % 6 == 0);
static_assert(v210_bytes == detail::FrameBytes);

// Upper bound of the explicit allocations in this file and in ExactCodec: FP16
// source, planar input, packed frame, readback ring, raw copy, codec buffers.
constexpr std::size_t pixels = std::size_t{frame_width} * frame_height;
static_assert(pixels * 8 + pixels * 4 + std::size_t{v210_bytes} * (1 + readback_slots + 1) +
              4 * detail::FrameBytes + detail::PayloadCapacity <= 256u * 1024 * 1024);

// Carries a report token: printable ASCII without spaces or separators.
class Failure {
public:
    explicit Failure(const char* token) noexcept
    {
        std::size_t n = 0;
        for (; token && token[n] && n + 1 < text_.size(); ++n) {
            const char c = token[n];
            const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_' || c == '-';
            text_[n] = plain ? c : '_';
        }
    }
    const char* token() const noexcept { return text_.data(); }

private:
    std::array<char, 64> text_{};
};

[[noreturn]] void fail(const char* token) { throw Failure(token); }

void check(HRESULT hr, const char* token, ID3D11Device* device = nullptr)
{
    if (SUCCEEDED(hr)) return;
    if (device && FAILED(device->GetDeviceRemovedReason())) fail("device_lost");
    fail(token);
}

class Apartment {
public:
    Apartment() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "com_unavailable"); }
    ~Apartment() { CoUninitialize(); }
    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;
};

class Clock {
public:
    auto origin() const noexcept { return start_; }
    long long us() const noexcept
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start_).count();
    }

private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

long long due_time(unsigned index) noexcept
{
    return static_cast<long long>(index) * 1'000'000 / frame_rate;
}

// Adds up user and kernel time of the whole process, encoder threads included.
class CpuMeter {
public:
    explicit CpuMeter(double& result) noexcept : result_(result), valid_(read(start_)) {}
    ~CpuMeter()
    {
        std::uint64_t end = 0;
        if (valid_ && read(end) && end >= start_)
            result_ = static_cast<double>(end - start_) / 10'000'000.0;
    }
    CpuMeter(const CpuMeter&) = delete;
    CpuMeter& operator=(const CpuMeter&) = delete;

private:
    static std::uint64_t ticks(const FILETIME& t) noexcept
    {
        return (std::uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime;
    }
    static bool read(std::uint64_t& value) noexcept
    {
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return false;
        value = ticks(kernel) + ticks(user);
        return true;
    }

    double& result_;
    std::uint64_t start_ = 0;
    bool valid_;
};

// Per-timer resolution; the system-wide timer period stays as it is.
class Timer {
public:
    Timer()
    {
        handle_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_ALL_ACCESS);
        if (!handle_) handle_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!handle_) fail("timer_unavailable");
    }
    ~Timer() { CloseHandle(handle_); }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

    HANDLE arm(long long delay_us)
    {
        LARGE_INTEGER when{};
        when.QuadPart = -10 * std::max(delay_us, 1LL);
        if (!SetWaitableTimer(handle_, &when, 0, nullptr, nullptr, FALSE)) fail("timer_failed");
        return handle_;
    }

private:
    HANDLE handle_ = nullptr;
};

struct Adapter {
    unsigned vendor = 0;
    unsigned device = 0;
};

constexpr unsigned intel_vendor = 0x8086;

template <class T>
bool read_property(IDXCoreAdapter* adapter, DXCoreAdapterProperty property, T& value)
{
    return adapter->IsPropertySupported(property) &&
           SUCCEEDED(adapter->GetProperty(property, sizeof(value), static_cast<void*>(&value)));
}

// AC-162. 8 bits are allowed on an integrated Intel GPU only. DXGI cannot tell,
// so ask DXCore about the same LUID. Whatever stays unknown is a failure. The
// library is loaded for the 8-bit modes alone and stays until process exit.
void require_integrated_intel(const DXGI_ADAPTER_DESC1& about)
{
    using Create = HRESULT(STDAPICALLTYPE*)(REFIID, void**);
    if (about.VendorId != intel_vendor) fail("adapter_not_intel");
    const auto library = LoadLibraryExW(L"dxcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) fail("dxcore_unavailable");
    const auto create = reinterpret_cast<Create>(GetProcAddress(library, "DXCoreCreateAdapterFactory"));
    if (!create) fail("dxcore_unavailable");

    ComPtr<IDXCoreAdapterFactory> factory;
    ComPtr<IDXCoreAdapter> adapter;
    check(create(IID_PPV_ARGS(factory.GetAddressOf())), "dxcore_unavailable");
    check(factory->GetAdapterByLuid(about.AdapterLuid, IID_PPV_ARGS(adapter.GetAddressOf())),
          "dxcore_adapter_not_found");

    LUID luid{};
    bool hardware = false, integrated = false;
    if (!read_property(adapter.Get(), DXCoreAdapterProperty::InstanceLuid, luid) ||
        !read_property(adapter.Get(), DXCoreAdapterProperty::IsHardware, hardware) ||
        !read_property(adapter.Get(), DXCoreAdapterProperty::IsIntegrated, integrated))
        fail("adapter_integrated_unknown");
    if (luid.LowPart != about.AdapterLuid.LowPart || luid.HighPart != about.AdapterLuid.HighPart)
        fail("dxcore_adapter_mismatch");
    if (!hardware) fail("adapter_is_software");
    if (!integrated) fail("adapter_not_integrated");
}

class Gpu {
public:
    Gpu(const Options& options, Adapter& identity)
    {
        ComPtr<IDXGIFactory1> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())), "dxgi_unavailable");
        ComPtr<IDXGIAdapter1> adapter;
        check(factory->EnumAdapters1(options.adapter, adapter.GetAddressOf()), "adapter_not_found");
        DXGI_ADAPTER_DESC1 about{};
        check(adapter->GetDesc1(&about), "adapter_not_found");
        identity.vendor = about.VendorId;
        identity.device = about.DeviceId;
        if (about.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) fail("adapter_is_software");

        if ((is_query(options.mode) || options.candidate >= 0) && about.VendorId != intel_vendor) fail("adapter_not_intel");
        if (is_8bit(options.mode)) require_integrated_intel(about);

        const bool video = is_hevc(options.mode) || is_query(options.mode);
        const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                  video ? D3D11_CREATE_DEVICE_VIDEO_SUPPORT : 0u, levels, ARRAYSIZE(levels),
                  D3D11_SDK_VERSION, device_.GetAddressOf(), nullptr, context_.GetAddressOf()),
              video ? "video_device_unavailable" : "device_unavailable");
        if (video) {
            // The encoder API shares the immediate context with this thread.
            ComPtr<ID3D11Multithread> threading;
            check(context_.As(&threading), "multithread_unsupported");
            threading->SetMultithreadProtected(TRUE);
        }

        ComPtr<ID3D11Device5> device5;
        check(device_.As(&device5), "fence_unsupported");
        check(context_.As(&context4_), "fence_unsupported");
        check(device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf())),
              "fence_unsupported", device());
        completed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!completed_) fail("event_unavailable");
    }
    ~Gpu()
    {
        // A pending notification may still use the event. Only a failed run
        // gets here with one, so leave the handle to process exit.
        if (completed_ && (!fence_ || fence_->GetCompletedValue() >= submitted_))
            CloseHandle(completed_);
    }
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;

    ID3D11Device* device() const noexcept { return device_.Get(); }
    ID3D11DeviceContext* context() const noexcept { return context_.Get(); }
    HANDLE event() const noexcept { return completed_; }

    // Marks the end of the work recorded so far and starts it.
    std::uint64_t submit()
    {
        const auto value = submitted_ + 1;
        check(context4_->Signal(fence_.Get(), value), "fence_failed", device());
        submitted_ = value;
        check(fence_->SetEventOnCompletion(value, completed_), "fence_failed", device());
        context_->Flush();
        return value;
    }
    bool finished(std::uint64_t value) const
    {
        const auto now = fence_->GetCompletedValue();
        if (now == UINT64_MAX) fail("device_lost");
        return now >= value;
    }
    void wait(std::uint64_t value) const
    {
        const Clock clock;
        while (!finished(value)) {
            const auto left = limit_us - clock.us();
            if (left <= 0) fail("gpu_timeout");
            if (WaitForSingleObject(completed_, static_cast<DWORD>(left / 1000 + 1)) == WAIT_FAILED)
                fail("wait_failed");
        }
    }

private:
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11Fence> fence_;
    HANDLE completed_ = nullptr;
    std::uint64_t submitted_ = 0;
};

ComPtr<ID3D11ComputeShader> compile(ID3D11Device* device, const std::string& source,
                                    const char* entry, bool hdr)
{
    const D3D_SHADER_MACRO macros[]{{"HDR", hdr ? "1" : "0"}, {"DRAW_POINTER", "0"},
                                    {nullptr, nullptr}};
    ComPtr<ID3DBlob> code, errors;
    check(D3DCompile(source.data(), source.size(), "compression.hlsl", macros, nullptr, entry,
              "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
              code.GetAddressOf(), errors.GetAddressOf()),
          "shader_compile_failed");
    ComPtr<ID3D11ComputeShader> shader;
    check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
              shader.GetAddressOf()),
          "shader_create_failed", device);
    return shader;
}

ComPtr<ID3D11Texture2D> make_texture(ID3D11Device* device, DXGI_FORMAT format, UINT bind,
                                     const char* token)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = frame_width;
    desc.Height = frame_height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind;
    ComPtr<ID3D11Texture2D> texture;
    check(device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf()), token, device);
    return texture;
}

ComPtr<ID3D11UnorderedAccessView> make_view(ID3D11Device* device, ID3D11Texture2D* texture,
                                            DXGI_FORMAT format, const char* token)
{
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = format;
    desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11UnorderedAccessView> view;
    check(device->CreateUnorderedAccessView(texture, &desc, view.GetAddressOf()), token, device);
    return view;
}

ComPtr<ID3D11Buffer> make_constants(ID3D11Device* device, const std::array<UINT, 4>& values)
{
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(values);
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const D3D11_SUBRESOURCE_DATA initial{values.data(), 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    check(device->CreateBuffer(&desc, &initial, buffer.GetAddressOf()), "buffer_create_failed", device);
    return buffer;
}

// Binds one compute pass and removes its bindings again, so that no resource
// stays bound as input and output at once.
template <std::size_t N>
void dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, ID3D11Buffer* constants,
              ID3D11ShaderResourceView* input, UINT first,
              const std::array<ID3D11UnorderedAccessView*, N>& outputs, UINT x, UINT y)
{
    context->CSSetShader(shader, nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &constants);
    context->CSSetShaderResources(0, 1, &input);
    context->CSSetUnorderedAccessViews(first, static_cast<UINT>(N), outputs.data(), nullptr);
    context->Dispatch((x + 7) / 8, (y + 7) / 8, 1);
    ID3D11ShaderResourceView* no_input = nullptr;
    const std::array<ID3D11UnorderedAccessView*, N> no_outputs{};
    context->CSSetShaderResources(0, 1, &no_input);
    context->CSSetUnorderedAccessViews(first, static_cast<UINT>(N), no_outputs.data(), nullptr);
}

class Source {
public:
    Source(Gpu& gpu, bool hdr) : context_(gpu.context())
    {
        const auto device = gpu.device();
        // R8G8B8A8 rather than B8G8R8A8: typed UAV stores are guaranteed, and
        // the conversion shaders read the same channel values from both.
        const auto format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        shader_ = compile(device, generator_shader, "main", hdr);
        texture_ = make_texture(device, format,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                                "source_texture_failed");
        output_ = make_view(device, texture_.Get(), format, "source_view_failed");
        check(device->CreateShaderResourceView(texture_.Get(), nullptr, view_.GetAddressOf()),
              "source_view_failed", device);
        constants_ = make_constants(device, {});
    }
    void draw(unsigned scene, unsigned tick)
    {
        const std::array<UINT, 4> values{scene, tick, 41u + scene * 1009u, 0u};
        context_->UpdateSubresource(constants_.Get(), 0, nullptr, values.data(), 0, 0);
        dispatch<1>(context_, shader_.Get(), constants_.Get(), nullptr, 0, {output_.Get()},
                    frame_width, frame_height);
    }
    ID3D11ShaderResourceView* view() const noexcept { return view_.Get(); }

private:
    ID3D11DeviceContext* context_;
    ComPtr<ID3D11ComputeShader> shader_;
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11UnorderedAccessView> output_;
    ComPtr<ID3D11ShaderResourceView> view_;
    ComPtr<ID3D11Buffer> constants_;
};

// The v210 path of the sender: pack on the GPU, copy to a readback ring.
class Readback {
public:
    Readback(Gpu& gpu, bool hdr) : gpu_(gpu)
    {
        const auto device = gpu.device();
        shader_ = compile(device, fr::capture::kShader, "main", hdr);
        constants_ = make_constants(device, {frame_width, frame_height, v210_blocks, 0u});

        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = v210_bytes;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        check(device->CreateBuffer(&desc, nullptr, packed_.GetAddressOf()), "buffer_create_failed", device);

        D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        view.Buffer.NumElements = v210_bytes / 4;
        view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        check(device->CreateUnorderedAccessView(packed_.Get(), &view, output_.GetAddressOf()),
              "buffer_view_failed", device);

        desc = {};
        desc.ByteWidth = v210_bytes;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& slot : staging_)
            check(device->CreateBuffer(&desc, nullptr, slot.GetAddressOf()), "readback_create_failed", device);
    }
    void record(ID3D11ShaderResourceView* source, unsigned slot)
    {
        dispatch<1>(gpu_.context(), shader_.Get(), constants_.Get(), source, 0, {output_.Get()},
                    v210_blocks, frame_height);
        gpu_.context()->CopyResource(staging_[slot].Get(), packed_.Get());
    }
    // Call after the fence of this slot has completed.
    template <class Use> void read(unsigned slot, Use use)
    {
        struct Mapping {
            ID3D11DeviceContext* context;
            ID3D11Buffer* buffer;
            ~Mapping() { context->Unmap(buffer, 0); }
        };
        const auto context = gpu_.context();
        const auto buffer = staging_[slot].Get();
        const Clock clock;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        for (;;) {
            const auto hr = context->Map(buffer, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
                check(hr, "readback_failed", gpu_.device());
                break;
            }
            if (clock.us() >= limit_us) fail("readback_timeout");
            Sleep(0);
        }
        const Mapping mapping{context, buffer};
        use(static_cast<const void*>(mapped.pData));
    }

private:
    Gpu& gpu_;
    ComPtr<ID3D11ComputeShader> shader_;
    ComPtr<ID3D11Buffer> constants_, packed_;
    ComPtr<ID3D11UnorderedAccessView> output_;
    std::array<ComPtr<ID3D11Buffer>, readback_slots> staging_;
};

// Writes the encoder input directly on the GPU through typed planar views.
class Planar {
public:
    // Takes one of the HEVC modes.
    Planar(Gpu& gpu, bool hdr, Mode mode) : context_(gpu.context()), two_planes_(mode != Mode::Hevc422)
    {
        const auto device = gpu.device();
        const bool nv12 = mode == Mode::Hevc420_8;
        const auto source = std::string(fr::capture::kShader) + planar_shader;
        shader_ = compile(device, source,
                          nv12 ? "mainNV12" : two_planes_ ? "mainP010" : "mainY210", hdr);
        constants_ = make_constants(device, {frame_width, frame_height, 0u, 0u});
        if (two_planes_) {
            chroma_ = compile(device, source, nv12 ? "mainNV12Chroma" : "mainP010Chroma", hdr);
            texture_ = make_texture(device, nv12 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_P010,
                                    D3D11_BIND_UNORDERED_ACCESS,
                                    nv12 ? "nv12_texture_unsupported" : "p010_texture_unsupported");
            // The view format selects the plane.
            const auto token = nv12 ? "nv12_view_unsupported" : "p010_view_unsupported";
            first_ = make_view(device, texture_.Get(),
                               nv12 ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R16_UINT, token);
            second_ = make_view(device, texture_.Get(),
                                nv12 ? DXGI_FORMAT_R8G8_UINT : DXGI_FORMAT_R16G16_UINT, token);
        } else {
            texture_ = make_texture(device, DXGI_FORMAT_Y210, D3D11_BIND_UNORDERED_ACCESS,
                                    "y210_texture_unsupported");
            // One view element is one pair of pixels.
            first_ = make_view(device, texture_.Get(), DXGI_FORMAT_R16G16B16A16_UINT,
                               "y210_view_unsupported");
        }
    }
    void record(ID3D11ShaderResourceView* source)
    {
        if (two_planes_) {
            dispatch<1>(context_, shader_.Get(), constants_.Get(), source, 2,
                        {first_.Get()}, frame_width / 2, frame_height / 2);
            dispatch<1>(context_, chroma_.Get(), constants_.Get(), source, 3,
                        {second_.Get()}, frame_width / 2, frame_height / 2);
        }
        else
            dispatch<1>(context_, shader_.Get(), constants_.Get(), source, 1, {first_.Get()},
                        frame_width / 2, frame_height);
    }
    ID3D11Texture2D* texture() const noexcept { return texture_.Get(); }

private:
    ID3D11DeviceContext* context_;
    bool two_planes_;
    ComPtr<ID3D11ComputeShader> chroma_;
    ComPtr<ID3D11ComputeShader> shader_;
    ComPtr<ID3D11Buffer> constants_;
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11UnorderedAccessView> first_, second_;
};

struct Schedule {
    unsigned total;
    unsigned per_scene;
    explicit Schedule(unsigned seconds) noexcept
        : total(seconds * frame_rate), per_scene(total / scene_count) {}
    unsigned scene(unsigned index) const noexcept { return index / per_scene; }
    unsigned tick(unsigned index) const noexcept { return index % per_scene; }
};

void require_on_time(long long now, long long due)
{
    if (now - due > limit_us) fail("backlog");
}

// Generate, Raw, Exact and Verify. Verification also decodes every frame, so it
// is not held to 60 Hz: a frame is due when a readback slot becomes free.
void run_readback(const Options& options, Gpu& gpu, std::vector<Row>& rows, double& cpu)
{
    const Schedule schedule(options.seconds);
    const bool paced = options.mode != Mode::Verify;
    const bool pack = options.mode != Mode::Generate;
    Source source(gpu, options.hdr);
    std::unique_ptr<Readback> readback;
    if (pack) readback = std::make_unique<Readback>(gpu, options.hdr);
    std::vector<char> copy(options.mode == Mode::Raw ? v210_bytes : 0u);
    ExactCodec codec;
    Timer timer;

    const auto record = [&](unsigned index) {
        source.draw(schedule.scene(index), schedule.tick(index));
        if (readback) readback->record(source.view(), index % readback_slots);
        return gpu.submit();
    };
    gpu.wait(record(0)); // Driver compilation is not part of the measurement.

    struct Job {
        std::uint64_t fence;
        long long due, begin;
    };
    std::array<Job, readback_slots> jobs{};
    unsigned next = 0, done = 0;
    const CpuMeter meter(cpu);
    const Clock clock;
    while (done < schedule.total) {
        const auto now = clock.us();
        const bool more = next < schedule.total;
        const bool room = more && next - done < readback_slots;
        if (more && paced) require_on_time(now, due_time(next));
        if (room && (!paced || now >= due_time(next))) {
            auto& job = jobs[next % readback_slots];
            job.due = paced ? due_time(next) : now;
            job.begin = now;
            job.fence = record(next);
            ++next;
            continue;
        }

        if (next != done && gpu.finished(jobs[done % readback_slots].fence)) {
            const auto slot = done % readback_slots;
            unsigned bytes = 0;
            bool key = false;
            long long finished = 0;
            if (readback) {
                readback->read(slot, [&](const void* raw) {
                    if (options.mode == Mode::Raw) {
                        std::memcpy(copy.data(), raw, v210_bytes);
                        consume_raw(copy.data());
                        bytes = v210_bytes;
                        key = true;
                    } else if (!codec.process(raw, done, options.mode == Mode::Verify, bytes, key) ||
                               !bytes) {
                        fail(options.mode == Mode::Verify ? "verify_failed" : "codec_failed");
                    }
                    finished = clock.us();
                });
            } else {
                finished = clock.us();
            }
            rows.push_back({done, schedule.scene(done), bytes, key, jobs[slot].due,
                            jobs[slot].begin, finished});
            require_on_time(finished, jobs[slot].due);
            ++done;
            continue;
        }

        std::array<HANDLE, 2> handles{};
        DWORD count = 0;
        auto left = limit_us;
        if (next != done) {
            left = jobs[done % readback_slots].due + limit_us - now;
            if (left <= 0) fail("gpu_timeout");
            handles[count++] = gpu.event();
        }
        if (room) handles[count++] = timer.arm(due_time(next) - now);
        if (WaitForMultipleObjects(count, handles.data(), FALSE,
                                   static_cast<DWORD>(left / 1000 + 1)) == WAIT_FAILED)
            fail("wait_failed");
    }
}

// AC-166/168. An independent IDR. Never include it in the timed counters.
// The pixel trial keeps only synthetic samples and runs after encoder shutdown.
void run_sample(const Options& options, Gpu& gpu, std::string& summary)
{
    const bool nv12 = is_8bit(options.mode);
    {
        Planar planar(gpu, true, options.mode);
        if (options.pixels) {
            pixel_begin(nv12);
            if (!pixel_reference(planar.texture(), 0)) fail("pixel_reference_failed");
        } else {
            Source source(gpu, true);
            source.draw(0, 0);
            planar.record(source.view());
        }
        gpu.wait(gpu.submit());
        Encoder encoder;
        const auto require = [&](bool ok) {
            if (FAILED(gpu.device()->GetDeviceRemovedReason())) fail("device_lost");
            if (!ok) {
                const auto error = encoder.status();
                fail(error && *error && std::strcmp(error, "ok") != 0 ? error : "sample_failed");
            }
        };
        require(encoder.open(gpu.device(), true, true, nv12, options.candidate,
                             options.pixels ? pixel_packet : nullptr));
        std::vector<Encoded> packets;
        encoder.start_timing(std::chrono::steady_clock::now());
        require(encoder.push(planar.texture(), 0, packets));
        require(encoder.finish(packets));
        if (packets.size()!=1 || packets[0].index || !packets[0].bytes || !packets[0].key)
            fail("sample_invalid");
    }
    std::ostringstream lines;
    lines.imbue(std::locale::classic());
    if (!write_hevc_diagnostics(lines) || !lines.good()) fail("sample_diagnostics");
    if (options.pixels) {
        std::ostringstream metrics;
        metrics.imbue(std::locale::classic());
        const bool ok = pixel_compare(metrics);
        summary = metrics.str();
        if (!ok || !metrics.good()) fail("pixels_unverified");
    }
}

void run_hevc(const Options& options, Gpu& gpu, std::vector<Row>& rows, double& cpu)
{
    const Schedule schedule(options.seconds);
    Source source(gpu, options.hdr);
    Planar planar(gpu, options.hdr, options.mode);
    Timer timer;

    const auto record = [&](unsigned index) {
        source.draw(schedule.scene(index), schedule.tick(index));
        planar.record(source.view());
    };
    record(0);
    gpu.wait(gpu.submit());

    Encoder encoder;
    const auto require = [&](bool success) {
        if (success) return;
        if (FAILED(gpu.device()->GetDeviceRemovedReason())) fail("device_lost");
        const char* reason = encoder.status();
        fail(reason && *reason && std::strcmp(reason, "ok") != 0 ? reason : "encoder_failed");
    };
    // The second flag selects 4:2:0, the last one narrows it to 8-bit NV12.
    require(encoder.open(gpu.device(), options.hdr, options.mode != Mode::Hevc422,
                         options.mode == Mode::Hevc420_8, options.candidate));

    struct Frame {
        long long begin = 0;
        bool done = false;
    };
    std::vector<Frame> frames(schedule.total);
    std::vector<Encoded> packets;
    packets.reserve(64);
    unsigned pushed = 0, oldest = 0;

    const CpuMeter meter(cpu);
    const Clock clock;
    encoder.start_timing(clock.origin());
    const auto collect = [&] {
        const auto now = clock.us();
        bool late = false;
        for (const auto& packet : packets) {
            if (packet.index >= pushed || frames[packet.index].done) fail("packet_index_invalid");
            if (!packet.bytes) fail("packet_empty");
            auto& frame = frames[packet.index];
            frame.done = true;
            const auto due = due_time(packet.index);
            const auto observed = std::chrono::duration_cast<std::chrono::microseconds>(
                packet.observed - clock.origin()).count();
            rows.push_back({packet.index, schedule.scene(packet.index), packet.bytes, packet.key,
                            due, frame.begin, observed});
            late = late || observed - due > limit_us;
        }
        packets.clear();
        while (oldest < pushed && frames[oldest].done) ++oldest;
        if (late || (oldest < pushed && now - due_time(oldest) > limit_us)) fail("encoder_backlog");
    };

    // Keeps what was completed even if the call failed. The encoder's own
    // reason then takes precedence over the lag it caused.
    const auto settle = [&](bool success) {
        try {
            collect();
        } catch (const Failure&) {
            require(success);
            throw;
        }
        require(success);
    };

    for (unsigned index = 0; index < schedule.total; ++index) {
        const auto due = due_time(index);
        auto now = clock.us();
        for (; now < due; now = clock.us()) {
            const auto left=due_time(oldest)+limit_us-now;
            if (left<=0) fail("encoder_backlog");
            HANDLE events[]{timer.arm(due-now),encoder.wake_event()};
            const auto result=WaitForMultipleObjects(2,events,FALSE,static_cast<DWORD>((left+999)/1000));
            if (result==WAIT_FAILED) fail("wait_failed");
            if (result==WAIT_TIMEOUT) fail("encoder_backlog");
            if (result==WAIT_OBJECT_0+1) settle(encoder.poll(packets));
        }
        require_on_time(now, due);
        frames[index].begin = now;
        record(index);
        const bool accepted = encoder.push(planar.texture(), index, packets);
        pushed = index + 1;
        settle(accepted);
    }
    settle(encoder.finish(packets));
}

// AC-163. Asks the installed runtime only. No frame is generated or encoded.
Failure run_query(const Options& options, Gpu& gpu)
{
    const Failure outcome(query_vpl(gpu.device(), is_8bit(options.mode) ? 8u : 10u,
                                    options.mode == Mode::Vpl422));
    if (FAILED(gpu.device()->GetDeviceRemovedReason())) fail("device_lost");
    // "ok" belongs to timed tests. An empty token carries no evidence either.
    if (!*outcome.token() || std::strcmp(outcome.token(), "ok") == 0) fail("query_unverified");
    return outcome;
}

} // namespace

int run(const Options& options)
{
    Failure status("internal_error");
    std::vector<Row> rows;
    Adapter adapter;
    std::string sample;
    double cpu = -1;
    try {
        const bool known = options.mode == Mode::Generate || options.mode == Mode::Raw ||
                           options.mode == Mode::Exact || options.mode == Mode::Verify ||
                           is_hevc(options.mode) || is_query(options.mode);
        if (!known || (options.seconds != 10 && options.seconds != 180) ||
            (is_hdr_only(options.mode) && !options.hdr))
            fail("invalid_options");
        if (is_query(options.mode)) {
            // AC-167. Pairs around construction, query, GPU and COM teardown.
            vpl_mark(1);
            {
                const Apartment apartment;
                vpl_mark(2);
                {
                    Gpu gpu(options, adapter);
                    vpl_mark(3);
                    status = run_query(options, gpu);
                    vpl_mark(4);
                }
                vpl_mark(5);
            }
            vpl_mark(6);
        } else if (options.pixels) {
            const Apartment apartment;
            Gpu gpu(options, adapter);
            run_sample(options, gpu, sample);
            status = Failure("pixels_measured");
        } else {
            const auto total = Schedule(options.seconds).total;
            rows.reserve(total);
            {
                const Apartment apartment; // Outlives every COM object of the run.
                Gpu gpu(options, adapter);
                if (is_hevc(options.mode)) {
                    if (options.candidate>=0 && options.seconds==180)
                        run_sample(options, gpu, sample);
                    run_hevc(options, gpu, rows, cpu);
                } else
                    run_readback(options, gpu, rows, cpu);
            }
            if (rows.size() != total) fail("missing_frames");
            status = Failure("ok");
        }
    } catch (const Failure& failure) {
        status = failure;
    } catch (const std::bad_alloc&) {
        status = Failure("out_of_memory");
    } catch (...) {
        status = Failure("internal_error");
    }

    try {
        if (is_query(options.mode)) vpl_mark(7);
        const bool written = report(options, status.token(), rows, cpu, adapter.vendor, adapter.device, sample);
        if (is_query(options.mode)) {
            vpl_mark(8, written ? 0 : -1);
            if (!vpl_trace_valid()) return 1;
        }
        const char* expected = is_query(options.mode) ? "query_supported" :
                               options.pixels ? "pixels_measured" : "ok";
        return written && std::strcmp(status.token(), expected) == 0 ? 0 : 1;
    } catch (...) {
        return 1;
    }
}

} // namespace fr41
