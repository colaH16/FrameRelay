#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "compression_hevc.hpp"

#include <windows.h>
#include <objbase.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <strmif.h>
#include <codecapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <new>
#include <utility>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

namespace fr41 {
namespace {

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

constexpr UINT32 kWidth=1920, kHeight=1200, kRate=60;
constexpr UINT32 kBitrate=100'000'000;
constexpr UINT32 kGop=60;
constexpr ULONGLONG kWaitMs=500;       // Longest wait without progress.
constexpr ULONGLONG kDrainMs=500;      // Longest drain, even with progress.
constexpr DWORD kPacketLimit=16u<<20;
constexpr DWORD kHeaderLimit=1u<<20;
constexpr std::size_t kSurfaces=16;    // Private input copies.
constexpr std::size_t kMaxPending=64;  // Submitted frames without a packet.
constexpr unsigned kMaxFormatChanges=4;
constexpr LONGLONG kSecond=10'000'000; // Media Foundation time unit is 100 ns.
constexpr LONGLONG kTimeTolerance=1000;

constexpr LONGLONG frame_time(LONGLONG index) { return (index*kSecond+kRate/2)/kRate; }

// ---------------------------------------------------------------------------
// Bitstream checks. These read the compressed headers only, never pixels.

class BitReader {
public:
    BitReader(const uint8_t* data,std::size_t size) : data_(data), bits_(size*8) {}
    bool good() const { return good_; }
    uint32_t bits(unsigned count) {
        if (!good_ || count>32 || count>bits_-at_) { good_=false; return 0; }
        uint64_t value=0;
        for (unsigned i=0;i<count;++i,++at_)
            value=(value<<1)|((data_[at_/8]>>(7-at_%8))&1u);
        return static_cast<uint32_t>(value);
    }
    bool flag() { return bits(1)!=0; }
    void skip(std::size_t count) {
        if (!good_ || count>bits_-at_) good_=false;
        else at_+=count;
    }
    uint32_t ue() {
        unsigned zeros=0;
        while (good_ && !flag())
            if (++zeros>31) good_=false;
        if (!good_) return 0;
        return ((1u<<zeros)-1u)+bits(zeros);
    }
    // For values that the specification limits. A larger value is malformed.
    uint32_t ue(uint32_t limit) {
        const auto value=ue();
        if (value>limit) good_=false;
        return good_ ? value : 0;
    }

private:
    const uint8_t* data_;
    std::size_t bits_, at_=0;
    bool good_=true;
};

struct Sps {
    uint32_t profile=0, compatible=0, chroma=0, luma_depth=0, chroma_depth=0;
    uint64_t width=0, height=0;
    bool full_range=false, described=false;
    uint32_t primaries=2, transfer=2, matrix=2; // 2 is "unspecified".
};

void skip_scaling_lists(BitReader& r)
{
    for (unsigned size=0;size<4;++size)
        for (unsigned matrix=0;matrix<6 && r.good();matrix+=size==3 ? 3 : 1) {
            if (!r.flag()) { r.ue(); continue; }
            const unsigned count=std::min(64u,1u<<(4+(size<<1)));
            if (size>1) r.ue(); // se(v) has the same length as ue(v).
            for (unsigned i=0;i<count && r.good();++i) r.ue();
        }
}

// Short-term reference picture sets can be predicted from the previous set, so
// their length is known only if the actual deltas are tracked.
void skip_reference_sets(BitReader& r)
{
    const auto sets=r.ue(64);
    std::vector<int64_t> previous;
    for (uint32_t set=0;set<sets && r.good();++set) {
        std::vector<int64_t> current;
        if (set && r.flag()) {
            const bool negative=r.flag();
            const int64_t magnitude=static_cast<int64_t>(r.ue(32767))+1;
            const int64_t shift=negative ? -magnitude : magnitude;
            for (std::size_t j=0;j<=previous.size() && r.good();++j) {
                const bool used=r.flag();
                const bool keep=used || r.flag();
                const int64_t delta=(j<previous.size() ? previous[j] : 0)+shift;
                if (keep && delta) current.push_back(delta);
            }
            // Past pictures first, each group by increasing distance.
            std::sort(current.begin(),current.end(),[](int64_t a,int64_t b) {
                if ((a<0)!=(b<0)) return a<0;
                return a<0 ? a>b : a<b;
            });
        } else {
            const auto past=r.ue(16), future=r.ue(16);
            int64_t delta=0;
            for (uint32_t i=0;i<past && r.good();++i) {
                delta-=static_cast<int64_t>(r.ue(32767))+1;
                r.skip(1);
                current.push_back(delta);
            }
            delta=0;
            for (uint32_t i=0;i<future && r.good();++i) {
                delta+=static_cast<int64_t>(r.ue(32767))+1;
                r.skip(1);
                current.push_back(delta);
            }
        }
        if (current.size()>16) { r.skip(SIZE_MAX); return; }
        previous=std::move(current);
    }
}

// nal includes the two byte NAL header.
bool parse_sps(const uint8_t* nal,std::size_t size,Sps& sps)
{
    if (size<3 || size>kHeaderLimit) return false;
    std::vector<uint8_t> rbsp;
    rbsp.reserve(size-2);
    unsigned zeros=0;
    for (std::size_t i=2;i<size;++i) {
        if (zeros>=2 && nal[i]==3) { zeros=0; continue; }
        zeros=nal[i] ? 0 : zeros+1;
        rbsp.push_back(nal[i]);
    }

    BitReader r(rbsp.data(),rbsp.size());
    r.skip(4);
    const auto layers=r.bits(3); // sps_max_sub_layers_minus1
    r.skip(1);
    if (layers>6) return false;

    r.skip(3);
    sps.profile=r.bits(5);
    sps.compatible=r.bits(32);
    r.skip(48+8); // Constraint flags and level.
    std::array<bool,8> layer_profile{}, layer_level{};
    for (uint32_t i=0;i<layers;++i) {
        layer_profile[i]=r.flag();
        layer_level[i]=r.flag();
    }
    if (layers) r.skip(std::size_t{2}*(8-layers));
    for (uint32_t i=0;i<layers;++i) {
        if (layer_profile[i]) r.skip(88);
        if (layer_level[i]) r.skip(8);
    }

    r.ue(15);
    sps.chroma=r.ue(3);
    if (sps.chroma==3) r.skip(1);
    sps.width=r.ue(65535);
    sps.height=r.ue(65535);
    if (r.flag()) {
        const uint64_t unit_x=sps.chroma==1 || sps.chroma==2 ? 2 : 1;
        const uint64_t unit_y=sps.chroma==1 ? 2 : 1;
        const uint64_t left=r.ue(65535), right=r.ue(65535), top=r.ue(65535), bottom=r.ue(65535);
        const auto crop_x=unit_x*(left+right), crop_y=unit_y*(top+bottom);
        if (crop_x>=sps.width || crop_y>=sps.height) return false;
        sps.width-=crop_x;
        sps.height-=crop_y;
    }
    sps.luma_depth=r.ue(8)+8;
    sps.chroma_depth=r.ue(8)+8;
    const auto poc_bits=r.ue(12)+4;
    for (uint32_t i=r.flag() ? 0 : layers;i<=layers && r.good();++i) { r.ue(); r.ue(); r.ue(); }
    for (int i=0;i<6;++i) r.ue();
    if (r.flag() && r.flag()) skip_scaling_lists(r);
    r.skip(2);
    if (r.flag()) { r.skip(8); r.ue(); r.ue(); r.skip(1); }
    skip_reference_sets(r);
    if (r.flag()) {
        const auto count=r.ue(32);
        r.skip(std::size_t{count}*(poc_bits+1));
    }
    r.skip(2);
    if (r.flag()) { // VUI, up to the colour description.
        if (r.flag() && r.bits(8)==255) r.skip(32);
        if (r.flag()) r.skip(1);
        if (r.flag()) {
            r.skip(3);
            sps.full_range=r.flag();
            sps.described=r.flag();
            if (sps.described) {
                sps.primaries=r.bits(8);
                sps.transfer=r.bits(8);
                sps.matrix=r.bits(8);
            }
        }
    }
    return r.good();
}

// Position after the next 00 00 01, or size if there is none.
std::size_t after_start_code(const uint8_t* data,std::size_t size,std::size_t from)
{
    for (std::size_t i=from;size>=3 && i<=size-3;++i)
        if (!data[i] && !data[i+1] && data[i+2]==1) return i+3;
    return size;
}

bool starts_with_start_code(const uint8_t* data,std::size_t size)
{
    std::size_t zeros=0;
    while (zeros<size && !data[zeros]) ++zeros;
    return zeros>=2 && zeros<size && data[zeros]==1;
}

// ---------------------------------------------------------------------------
// Media Foundation callbacks. They can outlive the encoder, so they own all
// they use and never refer to it.

struct Wake {
    HANDLE handle=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    Wake()=default;
    Wake(const Wake&)=delete;
    Wake& operator=(const Wake&)=delete;
    ~Wake() { if (handle) CloseHandle(handle); }
    void set() const noexcept { SetEvent(handle); }
};

// Counts the events of the asynchronous transform. Does not allocate.
class Events final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,IMFAsyncCallback> {
public:
    explicit Events(std::shared_ptr<Wake> wake) : wake_(std::move(wake)) {}

    HRESULT start(IMFMediaEventGenerator* generator) {
        {
            std::lock_guard lock(mutex_);
            generator_=generator;
        }
        return generator->BeginGetEvent(this,nullptr);
    }
    void stop() {
        ComPtr<IMFMediaEventGenerator> released;
        std::lock_guard lock(mutex_);
        released.Swap(generator_);
    }
    bool failed() { std::lock_guard lock(mutex_); return FAILED(error_); }
    bool drained() { std::lock_guard lock(mutex_); return drained_ && !outputs_; }
    bool wants_input() { std::lock_guard lock(mutex_); return inputs_!=0; }
    bool take_input() { return take(inputs_); }
    bool take_output() { return take(outputs_); }

    IFACEMETHODIMP GetParameters(DWORD*,DWORD*) noexcept override { return E_NOTIMPL; }
    IFACEMETHODIMP Invoke(IMFAsyncResult* result) noexcept override {
        ComPtr<IMFMediaEventGenerator> generator;
        {
            std::lock_guard lock(mutex_);
            generator=generator_;
        }
        if (!generator) return S_OK;

        ComPtr<IMFMediaEvent> event;
        MediaEventType type=MEUnknown;
        HRESULT outcome=S_OK;
        HRESULT hr=generator->EndGetEvent(result,event.GetAddressOf());
        if (SUCCEEDED(hr)) hr=event->GetType(&type);
        if (SUCCEEDED(hr)) hr=event->GetStatus(&outcome);
        if (SUCCEEDED(hr)) hr=outcome;
        if (SUCCEEDED(hr) && type==MEError) hr=E_FAIL;
        if (SUCCEEDED(hr)) {
            {
                std::lock_guard lock(mutex_);
                if (type==METransformNeedInput) ++inputs_;
                else if (type==METransformHaveOutput) ++outputs_;
                else if (type==METransformDrainComplete) drained_=true;
            }
            hr=generator->BeginGetEvent(this,nullptr);
        }
        if (FAILED(hr)) {
            std::lock_guard lock(mutex_);
            error_=hr;
        }
        wake_->set();
        return S_OK;
    }

private:
    bool take(unsigned& count) {
        std::lock_guard lock(mutex_);
        if (!count) return false;
        --count;
        return true;
    }

    std::shared_ptr<Wake> wake_;
    std::mutex mutex_;
    ComPtr<IMFMediaEventGenerator> generator_;
    unsigned inputs_=0, outputs_=0;
    bool drained_=false;
    HRESULT error_=S_OK;
};

// Called by a tracked sample once the transform has released it.
class Returned final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,IMFAsyncCallback> {
public:
    explicit Returned(std::shared_ptr<Wake> wake) : wake_(std::move(wake)) {}
    std::atomic<bool> busy{false};

    IFACEMETHODIMP GetParameters(DWORD*,DWORD*) noexcept override { return E_NOTIMPL; }
    IFACEMETHODIMP Invoke(IMFAsyncResult*) noexcept override {
        busy.store(false,std::memory_order_release);
        wake_->set();
        return S_OK;
    }

private:
    std::shared_ptr<Wake> wake_;
};

struct Surface {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<Returned> returned;
};

struct ActivateList {
    IMFActivate** items=nullptr;
    UINT32 count=0;
    ActivateList()=default;
    ActivateList(const ActivateList&)=delete;
    ActivateList& operator=(const ActivateList&)=delete;
    ~ActivateList() {
        for (UINT32 i=0;i<count;++i)
            if (items[i]) items[i]->Release();
        CoTaskMemFree(items);
    }
};

class BufferLock {
public:
    explicit BufferLock(IMFMediaBuffer* buffer) : buffer_(buffer) {
        locked_=SUCCEEDED(buffer_->Lock(&data,nullptr,&size));
    }
    ~BufferLock() { if (locked_) buffer_->Unlock(); }
    BufferLock(const BufferLock&)=delete;
    BufferLock& operator=(const BufferLock&)=delete;
    bool good() const { return locked_ && data; }
    BYTE* data=nullptr;
    DWORD size=0;

private:
    IMFMediaBuffer* buffer_;
    bool locked_=false;
};

bool same_object(IUnknown* a,IUnknown* b)
{
    ComPtr<IUnknown> x, y;
    return a && b && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(x.GetAddressOf()))) &&
        SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(y.GetAddressOf()))) && x.Get()==y.Get();
}

// Enumeration already filters by adapter. This rejects a transform whose own
// description contradicts the filter.
bool contradicts_adapter(IMFActivate* activate,const DXGI_ADAPTER_DESC1& adapter)
{
    LUID luid{};
    UINT32 size=0;
    if (SUCCEEDED(activate->GetBlob(MFT_ENUM_ADAPTER_LUID,reinterpret_cast<UINT8*>(&luid),
                                    sizeof(luid),&size)) &&
        (size!=sizeof(luid) || luid.LowPart!=adapter.AdapterLuid.LowPart ||
         luid.HighPart!=adapter.AdapterLuid.HighPart))
        return true;
    wchar_t vendor[64]{};
    if (SUCCEEDED(activate->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute,vendor,64,nullptr)) &&
        !_wcsnicmp(vendor,L"VEN_",4)) {
        wchar_t* end=nullptr;
        const auto id=std::wcstoul(vendor+4,&end,16);
        // Some vendors use a name instead of a PCI number. That proves nothing.
        if (end==vendor+8 && !*end && id!=adapter.VendorId) return true;
    }
    return false;
}

void prefer(ICodecAPI* codec,const GUID& key,UINT32 value)
{
    VARIANT v{};
    v.vt=VT_UI4;
    v.ulVal=value;
    static_cast<void>(codec->SetValue(&key,&v));
}

} // namespace

// ---------------------------------------------------------------------------

class Encoder::Impl {
public:
    ~Impl() { close(); }
    const char* status() const { return status_; }
    bool open(ID3D11Device* device,bool hdr,bool p010);
    bool push(ID3D11Texture2D* input,unsigned index,std::vector<Encoded>& output);
    bool finish(std::vector<Encoded>& output);
    void start_timing(std::chrono::steady_clock::time_point origin) { origin_=origin; }
    void* wake_event() const { return wake_->handle; }
    bool poll(std::vector<Encoded>& output) { return collect(output); }
    bool fail(const char* token);
    void close();

private:
    enum class State { closed, streaming, failed };

    bool start(IMFActivate* activate,const DXGI_ADAPTER_DESC1& adapter);
    void stop_transform();
    HRESULT describe(IMFMediaType* type,const GUID& subtype) const;
    const char* mismatch(IMFMediaType* type,const GUID& subtype,bool& complete) const;
    bool verify_types();
    bool create_texture(UINT bind,ComPtr<ID3D11Texture2D>& texture) const;
    bool choose_binding();
    Surface* free_surface();
    bool submit(Surface& surface,ID3D11Texture2D* input,unsigned index);
    bool collect(std::vector<Encoded>& output);
    bool change_format();
    bool accept(IMFSample* sample,std::vector<Encoded>& output);
    const char* check_sps(const uint8_t* nal,std::size_t size);
    const char* scan(const uint8_t* data,std::size_t size,bool& picture,bool& key);
    const char* check_sequence_header();
    bool wait(ULONGLONG deadline) const;
    std::chrono::steady_clock::time_point origin_{};
    long long remaining_us() const {
        const auto oldest=pending_.empty()?next_:pending_.front();
        return 500000LL+oldest*1000000LL/kRate-
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now()-origin_).count();
    }

    const GUID& input_subtype() const { return p010_ ? MFVideoFormat_P010 : MFVideoFormat_Y210; }
    DXGI_FORMAT input_format() const { return p010_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_Y210; }
    std::array<std::pair<GUID,UINT32>,4> colors() const {
        return {{
            {MF_MT_VIDEO_PRIMARIES,static_cast<UINT32>(hdr_ ? MFVideoPrimaries_BT2020 : MFVideoPrimaries_BT709)},
            {MF_MT_TRANSFER_FUNCTION,static_cast<UINT32>(hdr_ ? MFVideoTransFunc_2084 : MFVideoTransFunc_709)},
            {MF_MT_YUV_MATRIX,static_cast<UINT32>(hdr_ ? MFVideoTransferMatrix_BT2020_10
                                                       : MFVideoTransferMatrix_BT709)},
            {MF_MT_VIDEO_NOMINAL_RANGE,static_cast<UINT32>(MFNominalRange_16_235)},
        }};
    }

    const char* status_="not_open";
    State state_=State::closed;
    bool started_=false, hdr_=false, p010_=false;
    bool own_samples_=false, sps_valid_=false, color_negotiated_=false, received_=false;
    DWORD input_id_=0, output_id_=0, output_size_=0, output_alignment_=0;
    UINT bind_=0;
    unsigned next_=0, format_changes_=0;
    std::vector<unsigned> pending_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    ComPtr<Events> events_;
    std::shared_ptr<Wake> wake_;
    std::vector<Surface> surfaces_;
};

bool Encoder::Impl::fail(const char* token)
{
    status_=device_ && FAILED(device_->GetDeviceRemovedReason()) ? "device_removed" : token;
    state_=State::failed;
    return false;
}

bool Encoder::Impl::wait(ULONGLONG deadline) const
{
    const auto now=GetTickCount64();
    const auto left=remaining_us();
    if(now>=deadline || left<=0) return false;
    const auto ms=std::min<ULONGLONG>(deadline-now,static_cast<ULONGLONG>((left+999)/1000));
    return WaitForSingleObject(wake_->handle,static_cast<DWORD>(ms))==WAIT_OBJECT_0;
}

void Encoder::Impl::stop_transform()
{
    // Stop listening first: shutdown completes the outstanding event request.
    if (events_) events_->stop();
    if (transform_) {
        ComPtr<IMFShutdown> shutdown;
        if (SUCCEEDED(transform_.As(&shutdown))) shutdown->Shutdown();
    }
    if (activate_) activate_->ShutdownObject();
    transform_.Reset();
    activate_.Reset();
    events_.Reset();
}

void Encoder::Impl::close()
{
    stop_transform();
    surfaces_.clear();
    pending_.clear();
    manager_.Reset();
    context_.Reset();
    device_.Reset();
    wake_.reset();
    if (started_) {
        MFShutdown();
        started_=false;
    }
    if (state_==State::streaming) state_=State::closed;
}

bool Encoder::Impl::open(ID3D11Device* device,bool hdr,bool p010)
{
    close();
    state_=State::closed;
    status_="not_open";
    hdr_=hdr;
    p010_=p010;
    next_=0;
    if (!device) return fail("device_missing");
    device_=device;
    device_->GetImmediateContext(context_.GetAddressOf());

    UINT support=0;
    if (FAILED(device_->CheckFormatSupport(input_format(),&support)) ||
        !(support&D3D11_FORMAT_SUPPORT_TEXTURE2D))
        return fail("surface_format_unsupported");

    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> parent;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 description{};
    if (FAILED(device_.As(&dxgi)) || FAILED(dxgi->GetAdapter(parent.GetAddressOf())) ||
        FAILED(parent.As(&adapter)) || FAILED(adapter->GetDesc1(&description)))
        return fail("adapter_unknown");
    if (description.Flags&DXGI_ADAPTER_FLAG_SOFTWARE) return fail("adapter_is_software");

    // The transform uses the device from its own threads.
    ComPtr<ID3D11Multithread> threads;
    if (FAILED(device_.As(&threads)) && FAILED(context_.As(&threads)))
        return fail("device_not_thread_safe");
    threads->SetMultithreadProtected(TRUE);

    // Absent on Windows editions without the Media Feature Pack. With a delay
    // loaded mfplat.dll this turns a structured exception into a status. The
    // module stays loaded because its worker threads may still be running.
    static const HMODULE platform=LoadLibraryExW(L"mfplat.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!platform) return fail("media_foundation_missing");
    if (FAILED(MFStartup(MF_VERSION,MFSTARTUP_LITE))) return fail("media_foundation_startup");
    started_=true;

    wake_=std::make_shared<Wake>();
    if (!wake_->handle) return fail("event_creation");

    UINT token=0;
    if (FAILED(MFCreateDXGIDeviceManager(&token,manager_.GetAddressOf())) ||
        FAILED(manager_->ResetDevice(device_.Get(),token)))
        return fail("device_manager");

    ComPtr<IMFAttributes> filter;
    if (FAILED(MFCreateAttributes(filter.GetAddressOf(),1)) ||
        FAILED(filter->SetBlob(MFT_ENUM_ADAPTER_LUID,
            reinterpret_cast<const UINT8*>(&description.AdapterLuid),sizeof(description.AdapterLuid))))
        return fail("encoder_enumeration");
    const MFT_REGISTER_TYPE_INFO wanted{MFMediaType_Video,MFVideoFormat_HEVC};
    ActivateList list;
    if (FAILED(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,MFT_ENUM_FLAG_HARDWARE|MFT_ENUM_FLAG_SORTANDFILTER,
                        nullptr,&wanted,filter.Get(),&list.items,&list.count)))
        return fail("encoder_enumeration");

    // More than one is unusual, but all of them are hardware on this adapter
    // and each must accept the exact same configuration.
    fail("no_hardware_encoder");
    for (UINT32 i=0;i<list.count;++i) {
        if (!list.items[i]) continue;
        if (start(list.items[i],description)) {
            state_=State::streaming;
            status_="ok";
            return true;
        }
        stop_transform();
        surfaces_.clear();
    }
    return false;
}

HRESULT Encoder::Impl::describe(IMFMediaType* type,const GUID& subtype) const
{
    HRESULT hr=type->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video);
    if (SUCCEEDED(hr)) hr=type->SetGUID(MF_MT_SUBTYPE,subtype);
    if (SUCCEEDED(hr)) hr=MFSetAttributeSize(type,MF_MT_FRAME_SIZE,kWidth,kHeight);
    if (SUCCEEDED(hr)) hr=MFSetAttributeRatio(type,MF_MT_FRAME_RATE,kRate,1);
    if (SUCCEEDED(hr)) hr=MFSetAttributeRatio(type,MF_MT_PIXEL_ASPECT_RATIO,1,1);
    if (SUCCEEDED(hr)) hr=type->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive);
    for (const auto& [key,value] : colors())
        if (SUCCEEDED(hr)) hr=type->SetUINT32(key,value);
    return hr;
}

// Null if nothing contradicts the request. complete tells whether the type
// states all colour attributes.
const char* Encoder::Impl::mismatch(IMFMediaType* type,const GUID& subtype,bool& complete) const
{
    GUID actual{};
    if (FAILED(type->GetGUID(MF_MT_SUBTYPE,&actual)) || actual!=subtype) return "negotiated_format_mismatch";
    UINT32 a=0, b=0;
    if (FAILED(MFGetAttributeSize(type,MF_MT_FRAME_SIZE,&a,&b)) || a!=kWidth || b!=kHeight)
        return "negotiated_size_mismatch";
    if (SUCCEEDED(MFGetAttributeRatio(type,MF_MT_FRAME_RATE,&a,&b)) &&
        (!b || a!=uint64_t{kRate}*b))
        return "negotiated_rate_mismatch";
    complete=true;
    for (const auto& [key,value] : colors()) {
        if (FAILED(type->GetUINT32(key,&a))) complete=false;
        else if (a!=value) return "negotiated_color_mismatch";
    }
    return nullptr;
}

bool Encoder::Impl::verify_types()
{
    ComPtr<IMFMediaType> input, output;
    if (FAILED(transform_->GetInputCurrentType(input_id_,input.GetAddressOf())) ||
        FAILED(transform_->GetOutputCurrentType(output_id_,output.GetAddressOf())))
        return fail("negotiated_type_unavailable");
    bool input_color=false, output_color=false;
    if (const auto error=mismatch(input.Get(),input_subtype(),input_color)) return fail(error);
    if (const auto error=mismatch(output.Get(),MFVideoFormat_HEVC,output_color)) return fail(error);
    color_negotiated_=output_color;

    MFT_OUTPUT_STREAM_INFO info{};
    if (FAILED(transform_->GetOutputStreamInfo(output_id_,&info))) return fail("output_stream_info");
    own_samples_=!(info.dwFlags&(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES|MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
    output_size_=info.cbSize;
    output_alignment_=info.cbAlignment;
    if (own_samples_ && (output_size_>kPacketLimit || output_alignment_>65536))
        return fail("output_buffer_limit");
    if (own_samples_ && !output_size_) return fail("output_stream_info");
    return true;
}

bool Encoder::Impl::start(IMFActivate* activate,const DXGI_ADAPTER_DESC1& adapter)
{
    sps_valid_=color_negotiated_=received_=false;
    format_changes_=0;
    if (contradicts_adapter(activate,adapter)) return fail("encoder_adapter_mismatch");
    activate_=activate;
    if (FAILED(activate_->ActivateObject(IID_PPV_ARGS(transform_.GetAddressOf()))))
        return fail("encoder_activation");

    ComPtr<IMFAttributes> attributes;
    if (FAILED(transform_->GetAttributes(attributes.GetAddressOf())) || !attributes)
        return fail("encoder_attributes");
    UINT32 value=0;
    if (FAILED(activate_->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute,&value)) &&
        FAILED(attributes->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute,&value)))
        return fail("encoder_not_hardware");
    value=0;
    if (FAILED(attributes->GetUINT32(MF_TRANSFORM_ASYNC,&value)) || !value) return fail("encoder_not_async");
    if (FAILED(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE))) return fail("encoder_unlock");
    value=0;
    if (FAILED(attributes->GetUINT32(MF_SA_D3D11_AWARE,&value)) || !value) return fail("encoder_not_d3d11");

    const auto ids=transform_->GetStreamIDs(1,&input_id_,1,&output_id_);
    if (ids==E_NOTIMPL) input_id_=output_id_=0;
    else if (FAILED(ids)) return fail("encoder_streams");

    if (FAILED(transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                         reinterpret_cast<ULONG_PTR>(manager_.Get()))))
        return fail("encoder_device_rejected");

    // Preferences. They change size and delay, but not the validity of a
    // packet, so an encoder that lacks one of them can still be measured.
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(transform_.As(&codec))) {
        prefer(codec.Get(),CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR);
        prefer(codec.Get(),CODECAPI_AVEncCommonMeanBitRate,kBitrate);
        prefer(codec.Get(),CODECAPI_AVEncMPVGOPSize,kGop);
        prefer(codec.Get(),CODECAPI_AVEncMPVDefaultBPictureCount,0);
        VARIANT low{};
        low.vt=VT_BOOL;
        low.boolVal=VARIANT_TRUE;
        static_cast<void>(codec->SetValue(&CODECAPI_AVLowLatencyMode,&low));
    }

    // An encoder needs its output type first.
    ComPtr<IMFMediaType> output, input;
    const auto profile=static_cast<UINT32>(p010_ ? eAVEncH265VProfile_Main_420_10
                                                 : eAVEncH265VProfile_Main_422_10);
    if (FAILED(MFCreateMediaType(output.GetAddressOf())) || FAILED(MFCreateMediaType(input.GetAddressOf())) ||
        FAILED(describe(output.Get(),MFVideoFormat_HEVC)) || FAILED(describe(input.Get(),input_subtype())) ||
        FAILED(output->SetUINT32(MF_MT_AVG_BITRATE,kBitrate)) ||
        FAILED(output->SetUINT32(MF_MT_MPEG2_PROFILE,profile)))
        return fail("media_type_creation");
    if (FAILED(transform_->SetOutputType(output_id_,output.Get(),0)))
        return fail(p010_ ? "main10_unsupported" : "main422_10_unsupported");
    if (FAILED(transform_->SetInputType(input_id_,input.Get(),0)))
        return fail(p010_ ? "p010_input_unsupported" : "y210_input_unsupported");
    if (!verify_types() || !choose_binding()) return false;

    ComPtr<IMFMediaEventGenerator> generator;
    if (FAILED(transform_.As(&generator))) return fail("encoder_events");
    events_=Make<Events>(wake_);
    if (!events_) return fail("out_of_memory");
    if (FAILED(events_->start(generator.Get()))) return fail("encoder_events");
    if (FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0)) ||
        FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0)))
        return fail("encoder_start");
    return true;
}

bool Encoder::Impl::create_texture(UINT bind,ComPtr<ID3D11Texture2D>& texture) const
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=kWidth;
    desc.Height=kHeight;
    desc.MipLevels=1;
    desc.ArraySize=1;
    desc.Format=input_format();
    desc.SampleDesc.Count=1;
    desc.Usage=D3D11_USAGE_DEFAULT;
    desc.BindFlags=bind;
    return SUCCEEDED(device_->CreateTexture2D(&desc,nullptr,texture.ReleaseAndGetAddressOf()));
}

// Drivers differ in the bind flags they allow for these formats. The flags do
// not affect the content. Prefer those the transform asks for.
bool Encoder::Impl::choose_binding()
{
    UINT32 requested=0;
    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(transform_->GetInputStreamAttributes(input_id_,attributes.GetAddressOf())) && attributes)
        static_cast<void>(attributes->GetUINT32(MF_SA_D3D11_BINDFLAGS,&requested));
    const UINT candidates[]={requested,D3D11_BIND_RENDER_TARGET|D3D11_BIND_VIDEO_ENCODER,
                             D3D11_BIND_VIDEO_ENCODER,D3D11_BIND_RENDER_TARGET,D3D11_BIND_SHADER_RESOURCE};
    for (const auto bind : candidates) {
        Surface surface;
        if (!bind || !create_texture(bind,surface.texture)) continue;
        surface.returned=Make<Returned>(wake_);
        if (!surface.returned) return fail("out_of_memory");
        bind_=bind;
        surfaces_.push_back(std::move(surface));
        return true;
    }
    return fail("surface_creation");
}

// Null without a failure means that all surfaces are in use.
Surface* Encoder::Impl::free_surface()
{
    for (auto& surface : surfaces_)
        if (!surface.returned->busy.load(std::memory_order_acquire)) return &surface;
    if (surfaces_.size()>=kSurfaces) return nullptr;
    Surface surface;
    if (!create_texture(bind_,surface.texture)) { fail("surface_creation"); return nullptr; }
    surface.returned=Make<Returned>(wake_);
    if (!surface.returned) { fail("out_of_memory"); return nullptr; }
    surfaces_.push_back(std::move(surface));
    return &surfaces_.back();
}

bool Encoder::Impl::push(ID3D11Texture2D* input,unsigned index,std::vector<Encoded>& output)
{
    if (state_==State::closed) return fail("not_open");
    if (state_==State::failed) return false; // Keeps the first reason.
    if (index!=next_) return fail("index_not_contiguous");
    if (!input) return fail("input_missing");
    ComPtr<ID3D11Device> owner;
    input->GetDevice(owner.GetAddressOf());
    if (!same_object(owner.Get(),device_.Get())) return fail("input_device_mismatch");
    D3D11_TEXTURE2D_DESC desc{};
    input->GetDesc(&desc);
    if (desc.Width!=kWidth || desc.Height!=kHeight || desc.Format!=input_format() || desc.MipLevels!=1 ||
        desc.ArraySize!=1 || desc.SampleDesc.Count!=1 || desc.Usage!=D3D11_USAGE_DEFAULT)
        return fail("input_texture_mismatch");

    // Keep taking packets while waiting: a full output queue can be the very
    // reason why the encoder does not ask for input.
    const auto deadline=GetTickCount64()+kWaitMs;
    for (;;) {
        if (!collect(output)) return false;
        if (remaining_us()<=0) return fail("encoder_backlog");
        const bool wanted=events_->wants_input();
        if (wanted) {
            if (const auto surface=free_surface()) {
                if (!submit(*surface,input,index)) return false;
                break;
            }
            if (state_!=State::streaming) return false;
        }
        if (!wait(deadline)) return fail(wanted ? "surface_timeout" : "input_timeout");
    }
    return collect(output);
}

bool Encoder::Impl::submit(Surface& surface,ID3D11Texture2D* input,unsigned index)
{
    if (pending_.size()>=kMaxPending) return fail("output_stalled");
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFTrackedSample> tracked;
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D),surface.texture.Get(),0,FALSE,
                                         buffer.GetAddressOf())) ||
        FAILED(MFCreateTrackedSample(tracked.GetAddressOf())) || FAILED(tracked.As(&sample)))
        return fail("sample_creation");
    // Informative for a GPU surface. The transform reads the texture itself.
    DWORD length=0;
    if (SUCCEEDED(buffer->GetMaxLength(&length))) static_cast<void>(buffer->SetCurrentLength(length));
    const auto time=frame_time(index);
    if (FAILED(sample->AddBuffer(buffer.Get())) || FAILED(sample->SetSampleTime(time)) ||
        FAILED(sample->SetSampleDuration(frame_time(LONGLONG{index}+1)-time)))
        return fail("sample_creation");
    pending_.push_back(index);

    context_->CopyResource(surface.texture.Get(),input);

    // From here on the surface is free again when the last reference to the
    // sample is gone, also if the transform rejects it.
    surface.returned->busy.store(true,std::memory_order_release);
    if (FAILED(tracked->SetAllocator(surface.returned.Get(),nullptr))) {
        surface.returned->busy.store(false,std::memory_order_release);
        return fail("sample_tracking");
    }
    if (!events_->take_input()) return fail("input_protocol");
    if (FAILED(transform_->ProcessInput(input_id_,sample.Get(),0))) return fail("input_rejected");
    ++next_;
    return true;
}

bool Encoder::Impl::collect(std::vector<Encoded>& output)
{
    if (events_->failed()) return fail("encoder_event_error");
    const auto until=GetTickCount64()+kWaitMs;
    while (events_->take_output()) {
        if (GetTickCount64()>=until || remaining_us()<=0) return fail("output_timeout");
        ComPtr<IMFSample> sample;
        if (own_samples_) {
            ComPtr<IMFMediaBuffer> buffer;
            const DWORD alignment=output_alignment_ ? output_alignment_-1 : 0;
            if (FAILED(MFCreateSample(sample.GetAddressOf())) ||
                FAILED(MFCreateAlignedMemoryBuffer(output_size_,alignment,buffer.GetAddressOf())) ||
                FAILED(sample->AddBuffer(buffer.Get())))
                return fail("sample_creation");
        }
        MFT_OUTPUT_DATA_BUFFER data{};
        data.dwStreamID=output_id_;
        data.pSample=sample.Get();
        DWORD flags=0;
        const auto hr=transform_->ProcessOutput(0,1,&data,&flags);
        if (data.pEvents) data.pEvents->Release();
        // A sample provided by the transform comes with a reference.
        if (data.pSample && data.pSample!=sample.Get()) sample.Attach(data.pSample);

        if (hr==MF_E_TRANSFORM_STREAM_CHANGE) {
            // The transform announces the packet again after the new type.
            if (!change_format()) return false;
            continue;
        }
        // A spurious announcement. A packet that is really lost shows up in finish.
        if (hr==MF_E_TRANSFORM_NEED_MORE_INPUT) continue;
        if (FAILED(hr)) return fail("output_failed");
        if (!sample) return fail("output_sample_missing");
        if (!accept(sample.Get(),output)) return false;
    }
    return true;
}

// Encoders commonly do this once, to publish their sequence header. Accept it
// only if the new type still is what was requested.
bool Encoder::Impl::change_format()
{
    if (++format_changes_>kMaxFormatChanges) return fail("format_change_limit");
    ComPtr<IMFMediaType> type;
    if (FAILED(transform_->GetOutputAvailableType(output_id_,0,type.GetAddressOf())))
        return fail("format_change_unavailable");
    bool complete=false;
    if (const auto error=mismatch(type.Get(),MFVideoFormat_HEVC,complete)) return fail(error);
    if (!complete)
        for (const auto& [key,value] : colors())
            if (FAILED(type->SetUINT32(key,value))) return fail("format_change_rejected");
    if (FAILED(transform_->SetOutputType(output_id_,type.Get(),0))) return fail("format_change_rejected");
    sps_valid_=false;
    return verify_types();
}

const char* Encoder::Impl::check_sps(const uint8_t* nal,std::size_t size)
{
    Sps sps;
    if (!parse_sps(nal,size,sps)) return "sps_malformed";
    const uint32_t profile=p010_ ? 2 : 4; // Main 10, or format range extensions.
    if (sps.profile!=profile && !((sps.compatible>>(31-profile))&1u)) return "sps_profile_mismatch";
    if (sps.chroma!=(p010_ ? 1u : 2u)) return "sps_chroma_mismatch";
    if (sps.luma_depth!=10 || sps.chroma_depth!=10) return "sps_depth_mismatch";
    if (sps.width!=kWidth || sps.height!=kHeight) return "sps_size_mismatch";

    if (sps.full_range) return "sps_color_mismatch";
    const uint32_t gamut=hdr_ ? 9 : 1;
    // 6, 14 and 15 are the same curve as BT.709 under other names.
    const bool transfer=hdr_ ? sps.transfer==16
        : sps.transfer==1 || sps.transfer==6 || sps.transfer==14 || sps.transfer==15;
    const bool unspecified=sps.primaries==2 || sps.transfer==2 || sps.matrix==2;
    if ((sps.primaries!=2 && sps.primaries!=gamut) || (sps.transfer!=2 && !transfer) ||
        (sps.matrix!=2 && sps.matrix!=gamut))
        return "sps_color_mismatch";
    // Without a complete description in the stream, the negotiated output type
    // is the only statement of the colour space.
    if (unspecified && (hdr_ || !color_negotiated_)) return "color_unverified";
    sps_valid_=true;
    return nullptr;
}

// Reads up to the first coded slice and checks every SPS before it.
const char* Encoder::Impl::scan(const uint8_t* data,std::size_t size,bool& picture,bool& key)
{
    if (!starts_with_start_code(data,size)) return "packet_framing";
    for (auto at=after_start_code(data,size,0);at<size;) {
        if (size-at<2 || (data[at]&0x80)) return "packet_malformed";
        const unsigned type=(data[at]>>1)&0x3f;
        if (type<32) {
            picture=true;
            key=type>=16 && type<=21; // BLA, IDR and CRA.
            return nullptr;
        }
        const auto next=after_start_code(data,size,at);
        if (type==33) {
            // Up to four trailing bytes can belong to the next start code. They
            // follow the stop bit and are not read by the parser.
            if (const auto error=check_sps(data+at,next-at)) return error;
        }
        at=next;
    }
    return nullptr;
}

const char* Encoder::Impl::check_sequence_header()
{
    ComPtr<IMFMediaType> type;
    UINT8* blob=nullptr;
    UINT32 size=0;
    if (FAILED(transform_->GetOutputCurrentType(output_id_,type.GetAddressOf())) ||
        FAILED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER,&size)) || size>kHeaderLimit ||
        FAILED(type->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER,&blob,&size)))
        return "sps_missing";
    const std::unique_ptr<UINT8,decltype(&CoTaskMemFree)> owned(blob,CoTaskMemFree);
    bool picture=false, key=false;
    if (const auto error=scan(blob,size,picture,key)) return error;
    return sps_valid_ ? nullptr : "sps_missing";
}

bool Encoder::Impl::accept(IMFSample* sample,std::vector<Encoded>& output)
{
    LONGLONG time=0;
    if (FAILED(sample->GetSampleTime(&time)) || time<0) return fail("packet_time_missing");
    const auto found=std::find_if(pending_.begin(),pending_.end(),[&](unsigned index) {
        const auto difference=frame_time(index)-time;
        return difference<=kTimeTolerance && difference>=-kTimeTolerance;
    });
    // Unknown, or a second packet for the same frame.
    if (found==pending_.end()) return fail("packet_time_mismatch");

    ComPtr<IMFMediaBuffer> buffer;
    DWORD total=0;
    if (FAILED(sample->GetTotalLength(&total)) || total>kPacketLimit) return fail("packet_size");
    if (FAILED(sample->ConvertToContiguousBuffer(buffer.GetAddressOf()))) return fail("packet_buffer");
    Encoded packet{*found,0,false};
    {
        const BufferLock lock(buffer.Get());
        if (!lock.good()) return fail("packet_buffer");
        if (!lock.size) return fail("packet_empty");
        bool picture=false;
        if (const auto error=scan(lock.data,lock.size,picture,packet.key)) return fail(error);
        if (!picture) return fail("packet_without_picture");
        packet.bytes=lock.size;
    }
    if (!sps_valid_)
        if (const auto error=check_sequence_header()) return fail(error);
    if (!received_ && !packet.key) return fail("first_packet_not_key");
    received_=true;
    packet.observed=std::chrono::steady_clock::now();
    output.push_back(packet);
    pending_.erase(found);
    return true;
}

bool Encoder::Impl::finish(std::vector<Encoded>& output)
{
    if (state_==State::closed) return fail("not_open");
    if (state_==State::failed) return false;
    // Without a packet nothing about the encoder has been verified.
    if (!next_) return fail("no_frames");
    if (FAILED(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,input_id_)) ||
        FAILED(transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0)))
        return fail("drain_rejected");
    const auto begin=GetTickCount64();
    auto progress=begin;
    for (;;) {
        const auto before=pending_.size();
        if (!collect(output)) return false;
        if (events_->drained()) break;
        if (pending_.size()!=before) progress=GetTickCount64();
        if (!wait(std::min(progress+kWaitMs,begin+kDrainMs)) &&
            !events_->drained())
            return fail("drain_timeout");
    }
    if (!pending_.empty()) return fail("packet_missing");
    static_cast<void>(transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING,0));
    status_="ok";
    return true;
}

// ---------------------------------------------------------------------------
// Only allocation can throw here. Every failure releases the encoder at once
// and keeps its status.

Encoder::Encoder() : impl_(new(std::nothrow) Impl) {}
Encoder::~Encoder()=default;

void Encoder::start_timing(std::chrono::steady_clock::time_point origin) { impl_->start_timing(origin); }
void* Encoder::wake_event() const { return impl_->wake_event(); }
bool Encoder::poll(std::vector<Encoded>& output) {
    try { return impl_->poll(output); }
    catch (...) { return impl_->fail("out_of_memory"); }
}

bool Encoder::open(ID3D11Device* device,bool hdr,bool p010)
{
    if (!impl_) return false;
    bool good=false;
    try { good=impl_->open(device,hdr,p010); }
    catch (...) { impl_->fail("out_of_memory"); }
    if (!good) impl_->close();
    return good;
}

bool Encoder::push(ID3D11Texture2D* input,unsigned index,std::vector<Encoded>& output)
{
    if (!impl_) return false;
    bool good=false;
    try { good=impl_->push(input,index,output); }
    catch (...) { impl_->fail("out_of_memory"); }
    if (!good) impl_->close();
    return good;
}

bool Encoder::finish(std::vector<Encoded>& output)
{
    if (!impl_) return false;
    bool good=false;
    try { good=impl_->finish(output); }
    catch (...) { impl_->fail("out_of_memory"); }
    impl_->close();
    return good;
}

const char* Encoder::status() const { return impl_ ? impl_->status() : "out_of_memory"; }

} // namespace fr41
