#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "compression_candidate.hpp"
#include "compression_hevc.hpp"
#include "compression_sps.hpp"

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
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <new>
#include <ostream>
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
constexpr UINT32 kHeaderLimit=static_cast<UINT32>(kSpsLimit);
constexpr DWORD kTypeLimit=64;         // Media types read from one list.
constexpr unsigned kMaxProbes=4;       // Diagnostic instances after a rejection.
constexpr ULONGLONG kProbeMs=5000;     // No further diagnostic call after this.
constexpr std::size_t kSurfaces=16;    // Private input copies.
constexpr std::size_t kMaxPending=64;  // Submitted frames without a packet.
constexpr unsigned kMaxFormatChanges=4;
constexpr LONGLONG kSecond=10'000'000; // Media Foundation time unit is 100 ns.
constexpr LONGLONG kTimeTolerance=1000;

constexpr LONGLONG frame_time(LONGLONG index) { return (index*kSecond+kRate/2)/kRate; }

// ---------------------------------------------------------------------------
// AC-161/162. What happened, in numbers. Exists only once an encoder is opened.
// All storage is fixed, so taking a note cannot fail or change the outcome.
// Only the thread that uses the encoder writes here.

template <class T,std::size_t N> struct Bounded {
    std::array<T,N> items{};
    std::size_t size=0;
    unsigned dropped=0;
    T* add() {
        if (size==N) { ++dropped; return nullptr; }
        return &items[size++];
    }
};

enum class Kind : uint8_t { number, pair, guid, blob };
struct TypeField { const char* name; const GUID* key; Kind kind; };
const TypeField kTypeFields[]={
    {"subtype",&MF_MT_SUBTYPE,Kind::guid},
    {"size",&MF_MT_FRAME_SIZE,Kind::pair},
    {"rate",&MF_MT_FRAME_RATE,Kind::pair},
    {"pixel_aspect",&MF_MT_PIXEL_ASPECT_RATIO,Kind::pair},
    {"interlace",&MF_MT_INTERLACE_MODE,Kind::number},
    {"primaries",&MF_MT_VIDEO_PRIMARIES,Kind::number},
    {"transfer",&MF_MT_TRANSFER_FUNCTION,Kind::number},
    {"matrix",&MF_MT_YUV_MATRIX,Kind::number},
    {"range",&MF_MT_VIDEO_NOMINAL_RANGE,Kind::number},
    {"bitrate",&MF_MT_AVG_BITRATE,Kind::number},
    {"profile",&MF_MT_MPEG2_PROFILE,Kind::number},
    {"level",&MF_MT_MPEG2_LEVEL,Kind::number},
    {"header_bytes",&MF_MT_MPEG_SEQUENCE_HEADER,Kind::blob},
};
constexpr std::size_t kTypeFieldCount=std::size(kTypeFields);

enum class TypeSource : uint8_t {
    requested_output, requested_input, current_output, current_input, offered_output,
    available_output, available_input
};

constexpr std::size_t kCodecCount=5;
const char* const kCodecNames[kCodecCount]={"rate_control","bitrate","gop","b_frames","low_latency"};

struct StepNote { int attempt=-1, phase=0; const char* name=""; HRESULT hr=S_OK; };
struct ValueNote { HRESULT hr=S_OK; UINT64 value=0; };
struct TypeNote {
    int attempt=-1, phase=0;
    TypeSource source=TypeSource::requested_output;
    std::array<ValueNote,kTypeFieldCount> values{};
};
struct ListNote {
    int attempt=-1, phase=0;
    bool input=false, truncated=false;
    HRESULT end=S_OK;
    unsigned count=0, y210=0, p010=0, nv12=0, hevc=0;
    std::array<uint32_t,32> subtypes{};
};
struct TestNote { int attempt=-1, phase=0; bool input=false; int omitted=-1; HRESULT hr=S_OK; };
struct CodecNote { HRESULT set=E_NOTIMPL, get=E_NOTIMPL; UINT32 value=0; };
struct AttemptNote {
    const char* status="";
    int luid=0;        // 0 not stated, 1 same adapter, -1 another one.
    long vendor=-1;    // PCI number, -1 if not stated as a number.
    bool codec_api=false;
    std::array<CodecNote,kCodecCount> codec{};
};

struct Diagnostics {
    bool hdr=false, p010=false, nv12=false;
    const char* status="";
    HRESULT enumeration=S_OK;
    unsigned found=0, packets=0, keys=0, format_changes=0;
    int attempt=-1, phase=0; // Phase 1 is the separate diagnostic instance.
    // The capacities cover the worst case of 8 attempts, kMaxProbes probes and
    // kMaxFormatChanges format changes. Anything dropped invalidates the run.
    Bounded<AttemptNote,8> attempts;
    Bounded<StepNote,320> steps;
    Bounded<TypeNote,64> types;
    Bounded<ListNote,24> lists;
    Bounded<TestNote,64> tests;
    SpsLog sps;
    // AC-165. Reported only for a fixed candidate.
    bool fixed=false;
    CandidateReport candidate;
    NalCounts key_sets; // Key packets that carry at least one set of each kind.

    AttemptNote* current() {
        return attempt<0 ? nullptr : &attempts.items[static_cast<std::size_t>(attempt)];
    }
    bool complete() const {
        return !attempts.dropped && !steps.dropped && !types.dropped && !lists.dropped &&
            !tests.dropped && !sps.dropped;
    }
};
std::unique_ptr<Diagnostics> diagnostics;
// AC-168. The dedicated process opens at most twice. The first IDR check and
// timed instance must refer to the same entry. No identifier leaves memory.
std::unique_ptr<CandidateFacts> checked_entry;

// Takes a note of every result.
HRESULT step(const char* name,HRESULT hr)
{
    if (diagnostics)
        if (const auto note=diagnostics->steps.add())
            *note={diagnostics->attempt,diagnostics->phase,name,hr};
    return hr;
}

// For calls that repeat with every frame.
bool bad(const char* name,HRESULT hr)
{
    if (FAILED(hr)) step(name,hr);
    return FAILED(hr);
}

// Media Foundation derives a subtype from its FOURCC. 0 for any other GUID.
uint32_t fourcc(const GUID& subtype)
{
    GUID derived=MFVideoFormat_HEVC;
    derived.Data1=subtype.Data1;
    return subtype==derived ? static_cast<uint32_t>(subtype.Data1) : 0;
}

void note_type(IMFMediaType* type,TypeSource source)
{
    if (!diagnostics) return;
    const auto note=diagnostics->types.add();
    if (!note) return;
    note->attempt=diagnostics->attempt;
    note->phase=diagnostics->phase;
    note->source=source;
    for (std::size_t i=0;i<kTypeFieldCount;++i) {
        const auto& field=kTypeFields[i];
        auto& value=note->values[i];
        UINT32 number=0;
        GUID guid{};
        switch (field.kind) {
        case Kind::number: value.hr=type->GetUINT32(*field.key,&number); value.value=number; break;
        case Kind::pair:   value.hr=type->GetUINT64(*field.key,&value.value); break;
        case Kind::guid:   value.hr=type->GetGUID(*field.key,&guid); value.value=fourcc(guid); break;
        case Kind::blob:   value.hr=type->GetBlobSize(*field.key,&number); value.value=number; break;
        }
    }
}

// The HEVC code of a Media Foundation colour value, -1 if there is no known one.
int hevc_code(const GUID& key,UINT64 value)
{
    if (key==MF_MT_VIDEO_PRIMARIES) switch (value) {
        case MFVideoPrimaries_BT709: return 1;
        case MFVideoPrimaries_BT470_2_SysM: return 4;
        case MFVideoPrimaries_BT470_2_SysBG: return 5;
        case MFVideoPrimaries_SMPTE170M: return 6;
        case MFVideoPrimaries_SMPTE240M: return 7;
        case MFVideoPrimaries_BT2020: return 9;
        default: return -1;
    }
    if (key==MF_MT_TRANSFER_FUNCTION) switch (value) {
        case MFVideoTransFunc_709: return 1;
        case MFVideoTransFunc_22: return 4;
        case MFVideoTransFunc_28: return 5;
        case MFVideoTransFunc_240M: return 7;
        case MFVideoTransFunc_10: return 8;
        case MFVideoTransFunc_sRGB: return 13;
        case MFVideoTransFunc_2084: return 16;
        case MFVideoTransFunc_HLG: return 18;
        default: return -1;
    }
    if (key==MF_MT_YUV_MATRIX) switch (value) {
        case MFVideoTransferMatrix_BT709: return 1;
        case MFVideoTransferMatrix_BT601: return 6;
        case MFVideoTransferMatrix_SMPTE240M: return 7;
        case MFVideoTransferMatrix_BT2020_10:
        case MFVideoTransferMatrix_BT2020_12: return 9;
        default: return -1;
    }
    if (key==MF_MT_VIDEO_NOMINAL_RANGE) switch (value) { // The full range flag.
        case MFNominalRange_0_255: return 1;
        case MFNominalRange_16_235: return 0;
        default: return -1;
    }
    return -1;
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
    HRESULT error() { std::lock_guard lock(mutex_); return error_; }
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
    const auto note=diagnostics ? diagnostics->current() : nullptr;
    LUID luid{};
    UINT32 size=0;
    if (SUCCEEDED(activate->GetBlob(MFT_ENUM_ADAPTER_LUID,reinterpret_cast<UINT8*>(&luid),
                                    sizeof(luid),&size))) {
        const bool same=size==sizeof(luid) && luid.LowPart==adapter.AdapterLuid.LowPart &&
            luid.HighPart==adapter.AdapterLuid.HighPart;
        if (note) note->luid=same ? 1 : -1;
        if (!same) return true;
    }
    wchar_t vendor[64]{};
    if (SUCCEEDED(activate->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute,vendor,64,nullptr)) &&
        !_wcsnicmp(vendor,L"VEN_",4)) {
        wchar_t* end=nullptr;
        const auto id=std::wcstoul(vendor+4,&end,16);
        // Some vendors use a name instead of a PCI number. That proves nothing.
        if (end==vendor+8 && !*end) {
            if (note) note->vendor=static_cast<long>(id);
            if (id!=adapter.VendorId) return true;
        }
    }
    return false;
}

// All hardware HEVC encoders of the adapter. The flags and the filter must not
// differ between the measured and the diagnostic instance.
HRESULT enumerate(const DXGI_ADAPTER_DESC1& adapter,ActivateList& list)
{
    ComPtr<IMFAttributes> filter;
    HRESULT hr=MFCreateAttributes(filter.GetAddressOf(),1);
    if (SUCCEEDED(hr))
        hr=filter->SetBlob(MFT_ENUM_ADAPTER_LUID,reinterpret_cast<const UINT8*>(&adapter.AdapterLuid),
                           sizeof(adapter.AdapterLuid));
    const MFT_REGISTER_TYPE_INFO wanted{MFMediaType_Video,MFVideoFormat_HEVC};
    if (SUCCEEDED(hr))
        hr=MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,MFT_ENUM_FLAG_HARDWARE|MFT_ENUM_FLAG_SORTANDFILTER,
                    nullptr,&wanted,filter.Get(),&list.items,&list.count);
    return hr;
}

// AC-165. For comparison within this process only. The URL names a device
// instance and must never be reported.
std::vector<CandidateFacts> candidate_facts(const ActivateList& list)
{
    std::vector<CandidateFacts> result(list.count);
    for (UINT32 i=0;i<list.count;++i) {
        const auto activate=list.items[i];
        if (!activate) continue;
        auto& facts=result[i];
        facts.present=true;
        GUID id{};
        std::array<std::uint8_t,16> component{};
        static_assert(sizeof(id)==sizeof(component));
        if (SUCCEEDED(activate->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&id))) {
            std::memcpy(component.data(),&id,sizeof(id));
            if (component!=std::array<std::uint8_t,16>{}) facts.component=component;
        }
        wchar_t* text=nullptr;
        UINT32 length=0;
        if (SUCCEEDED(activate->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute,&length)) &&
            length<=4096 && SUCCEEDED(activate->GetAllocatedString(MFT_ENUM_HARDWARE_URL_Attribute,&text,&length))) {
            const std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> owned(text,CoTaskMemFree);
            if (text && length) facts.url.emplace(text,length);
        }
    }
    return result;
}

// Preferences. They change size and delay, but not the validity of a packet, so
// an encoder that lacks one of them can still be measured. index follows
// kCodecNames.
void prefer(ICodecAPI* codec,std::size_t index,const GUID& key,UINT32 value,bool is_flag=false)
{
    VARIANT v{};
    if (is_flag) {
        v.vt=VT_BOOL;
        v.boolVal=value ? VARIANT_TRUE : VARIANT_FALSE;
    } else {
        v.vt=VT_UI4;
        v.ulVal=value;
    }
    const auto hr=codec->SetValue(&key,&v);
    if (diagnostics && !diagnostics->phase)
        if (const auto note=diagnostics->current()) {
            note->codec_api=true;
            note->codec[index].set=hr;
        }
}

// What the encoder reports afterwards. Acceptance alone does not prove it.
void read_back(ICodecAPI* codec,std::size_t index,const GUID& key)
{
    const auto attempt=diagnostics ? diagnostics->current() : nullptr;
    if (!attempt) return;
    auto& note=attempt->codec[index];
    VARIANT v{};
    note.get=codec->GetValue(&key,&v);
    if (FAILED(note.get)) return;
    if (v.vt==VT_UI4) note.value=v.ulVal;
    else if (v.vt==VT_BOOL) note.value=v.boolVal!=VARIANT_FALSE;
    else note.get=DISP_E_TYPEMISMATCH;
}

} // namespace

// ---------------------------------------------------------------------------

class Encoder::Impl {
public:
    ~Impl() { close(); }
    const char* status() const { return status_; }
    bool open(ID3D11Device* device,bool hdr,bool p010,bool nv12,int candidate,PacketObserver observer);
    bool push(ID3D11Texture2D* input,unsigned index,std::vector<Encoded>& output);
    bool finish(std::vector<Encoded>& output);
    void start_timing(std::chrono::steady_clock::time_point origin) { origin_=origin; }
    void* wake_event() const { return wake_ ? wake_->handle : nullptr; }
    bool poll(std::vector<Encoded>& output) {
        if (state_==State::closed) return fail("not_open");
        return state_==State::streaming && collect(output);
    }
    bool fail(const char* token);
    void close();

private:
    enum class State { closed, streaming, failed };
    enum class Rejected { none, output, input };

    bool device_lost() const { return device_ && FAILED(device_->GetDeviceRemovedReason()); }
    const char* prepare(IMFActivate* activate);
    HRESULT make_types(ComPtr<IMFMediaType>& output,ComPtr<IMFMediaType>& input) const;
    bool start(IMFActivate* activate,const DXGI_ADAPTER_DESC1& adapter);
    bool probe_over(ULONGLONG deadline) const { return device_lost() || GetTickCount64()>=deadline; }
    void list_types(bool input,ULONGLONG deadline=0) const;
    void test_type(bool input,IMFMediaType* exact,int omitted) const;
    void probe(UINT32 index,UINT32 count,const GUID& id,const DXGI_ADAPTER_DESC1& adapter,Rejected rejected);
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
    const char* scan(SpsSource source,const uint8_t* data,std::size_t size,bool& picture,bool& key,
                     NalCounts* counts=nullptr);
    bool observe(const uint8_t* data,unsigned size,unsigned index) const;
    const char* check_sequence_header();
    bool wait(ULONGLONG deadline) const;
    std::chrono::steady_clock::time_point origin_{};
    long long remaining_us() const {
        const auto oldest=pending_.empty()?next_:pending_.front();
        return 500000LL+oldest*1000000LL/kRate-
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now()-origin_).count();
    }

    const GUID& input_subtype() const {
        return nv12_ ? MFVideoFormat_NV12 : p010_ ? MFVideoFormat_P010 : MFVideoFormat_Y210;
    }
    DXGI_FORMAT input_format() const {
        return nv12_ ? DXGI_FORMAT_NV12 : p010_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_Y210;
    }
    UINT32 profile() const {
        return static_cast<UINT32>(nv12_ ? eAVEncH265VProfile_Main_420_8
            : p010_ ? eAVEncH265VProfile_Main_420_10 : eAVEncH265VProfile_Main_422_10);
    }
    SpsExpect expected_sps() const {
        SpsExpect want;
        want.profile=nv12_ ? 1 : p010_ ? 2 : 4; // Main, Main 10, or range extensions.
        want.exact_profile=nv12_;
        want.chroma=p010_ ? 1 : 2;
        want.depth=nv12_ ? 8 : 10;
        want.width=kWidth;
        want.height=kHeight;
        want.hdr=hdr_;
        return want;
    }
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
    bool started_=false, hdr_=false, p010_=false, nv12_=false;
    bool own_samples_=false, received_=false;
    bool header_checked_=false, profile_conflict_=false;
    Rejected rejected_=Rejected::none;
    PacketObserver observer_=nullptr;
    bool stream_checked_=false;
    SpsSignal signal_;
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
    const bool lost=device_ && bad("device_removed_reason",device_->GetDeviceRemovedReason());
    status_=lost ? "device_removed" : token;
    state_=State::failed;
    if (diagnostics) {
        diagnostics->status=status_;
        if (const auto note=diagnostics->current()) note->status=status_;
    }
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

bool Encoder::Impl::open(ID3D11Device* device,bool hdr,bool p010,bool nv12,int candidate,
                         PacketObserver observer)
{
    close();
    state_=State::closed;
    status_="not_open";
    hdr_=hdr;
    p010_=p010;
    nv12_=nv12;
    observer_=observer;
    stream_checked_=false;
    next_=0;
    diagnostics.reset(new(std::nothrow) Diagnostics);
    if (!diagnostics) return fail("diagnostics_out_of_memory"); // No run without evidence.
    diagnostics->hdr=hdr;
    diagnostics->p010=p010;
    diagnostics->nv12=nv12;
    diagnostics->attempt=-1;
    diagnostics->phase=0;
    const bool fixed=candidate!=kNoCandidate;
    diagnostics->fixed=fixed;
    diagnostics->candidate={};
    diagnostics->candidate.ordinal=candidate;
    if (const auto error=check_candidate_request(candidate,hdr,p010)) return fail(error);
    // D-287. 8 bits exist only as an explicit 4:2:0 PQ trial on Intel graphics.
    if (nv12 && !p010) return fail("nv12_requires_420");
    if (nv12 && !hdr) return fail("nv12_requires_pq");
    if (!device) return fail("device_missing");
    device_=device;
    device_->GetImmediateContext(context_.GetAddressOf());

    UINT support=0;
    if (FAILED(step("format_support",device_->CheckFormatSupport(input_format(),&support))) ||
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
    if (nv12_ && description.VendorId!=0x8086) return fail("nv12_adapter_not_intel");
    if (fixed && description.VendorId!=0x8086) return fail("candidate_adapter_not_intel");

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
    if (FAILED(step("startup",MFStartup(MF_VERSION,MFSTARTUP_LITE)))) return fail("media_foundation_startup");
    started_=true;

    wake_=std::make_shared<Wake>();
    if (!wake_->handle) return fail("event_creation");

    UINT token=0;
    if (bad("create_device_manager",MFCreateDXGIDeviceManager(&token,manager_.GetAddressOf())) ||
        bad("reset_device_manager",manager_->ResetDevice(device_.Get(),token)))
        return fail("device_manager");

    ActivateList list;
    const auto enumerated=enumerate(description,list);
    if (diagnostics) {
        diagnostics->enumeration=enumerated;
        diagnostics->found=list.count;
    }
    if (FAILED(enumerated)) return fail("encoder_enumeration");

    // AC-165. The position means something only while the list stays the same, so
    // compare it with a second one before anything is activated.
    if (fixed) {
        ActivateList again;
        if (FAILED(step("enumerate_again",enumerate(description,again)))) return fail("encoder_enumeration");
        if (list.count>kCandidateSlots || again.count>kCandidateSlots)
            return fail("candidate_limit");
        auto facts=candidate_facts(list);
        if (const auto error=choose_candidate(facts,candidate_facts(again),candidate,diagnostics->candidate))
            return fail(error);
        auto& selected=facts[static_cast<unsigned>(candidate)];
        if (checked_entry && !same_entry(checked_entry.get(),selected))
            return fail("candidate_preflight_unconfirmed");
        checked_entry=std::make_unique<CandidateFacts>(std::move(selected));
    }

    // More than one is unusual, but all of them are hardware on this adapter
    // and each must accept the exact same configuration. A fixed candidate is
    // the only one that is ever started.
    fail("no_hardware_encoder");
    unsigned probes=0;
    for (UINT32 i=0;i<list.count;++i) {
        if (!list.items[i] || !candidate_allows(candidate,i)) continue;
        // Without a record the run could not pass. Count the transform as
        // dropped, do not try it, and keep the last recorded reason.
        if (!diagnostics->attempts.add()) continue;
        diagnostics->attempt=static_cast<int>(diagnostics->attempts.size)-1;
        GUID id{};
        static_cast<void>(list.items[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&id));
        if (start(list.items[i],description)) {
            state_=State::streaming;
            status_="ok";
            if (diagnostics) {
                diagnostics->status="opened";
                if (const auto note=diagnostics->current()) note->status="opened";
            }
            return true;
        }
        stop_transform();
        surfaces_.clear();
        if (device_lost()) break;
        // The outcome is settled by now. This only looks for its cause.
        if (rejected_!=Rejected::none && probes<kMaxProbes) {
            ++probes;
            diagnostics->phase=1;
            probe(i,list.count,id,description,rejected_);
            stop_transform();
            diagnostics->phase=0;
            if (device_lost()) return fail("device_removed");
        }
    }
    return false;
}

// AC-161. A clean instance of the transform that was rejected. Media types are
// only tested or, in their exact form, set. No variant is ever set and nothing
// is encoded.
void Encoder::Impl::probe(UINT32 index,UINT32 count,const GUID& id,const DXGI_ADAPTER_DESC1& adapter,
                          Rejected rejected)
{
    const auto deadline=GetTickCount64()+kProbeMs;
    const auto stop=[&] { return probe_over(deadline); };
    // An activation object may refuse to be used again after its shutdown.
    ActivateList list;
    if (FAILED(step("enumerate",enumerate(adapter,list)))) return;
    GUID same{};
    if (list.count!=count || !list.items[index] ||
        FAILED(list.items[index]->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&same)) || same!=id) {
        step("same_transform",MF_E_NOT_FOUND);
        return;
    }
    if (diagnostics->fixed) {
        const auto entries=candidate_facts(list);
        LUID reported{};
        UINT32 bytes=0;
        if (!same_entry(checked_entry.get(),entries[index]) ||
            FAILED(list.items[index]->GetBlob(MFT_ENUM_ADAPTER_LUID,reinterpret_cast<UINT8*>(&reported),
                                               sizeof(reported),&bytes)) || bytes!=sizeof(reported) ||
            reported.LowPart!=adapter.AdapterLuid.LowPart || reported.HighPart!=adapter.AdapterLuid.HighPart) {
            step("probe_identity_unconfirmed",MF_E_NOT_FOUND);
            return;
        }
    }
    ComPtr<IMFMediaType> output, input;
    if (stop() || prepare(list.items[index]) || FAILED(step("make_types",make_types(output,input)))) return;

    const bool for_input=rejected==Rejected::input;
    if (stop()) return;
    list_types(false,deadline);
    if (for_input) {
        if (stop() || FAILED(step("set_output",transform_->SetOutputType(output_id_,output.Get(),0)))) return;
        if (stop()) return;
        list_types(true,deadline);
    }
    const auto exact=for_input ? input.Get() : output.Get();
    if (stop()) return;
    test_type(for_input,exact,-1);
    if (stop()) return;
    // The same request once more. A different answer means it is not stable.
    const auto again=for_input ? step("set_input",transform_->SetInputType(input_id_,exact,0))
                               : step("set_output",transform_->SetOutputType(output_id_,exact,0));
    if (SUCCEEDED(again)) return;
    for (int omitted=0;omitted<static_cast<int>(colors().size()) && !stop();++omitted)
        test_type(for_input,exact,omitted);
}

// Media types offered in the current state. An absent format is not proof that
// the encoder lacks it. A probe passes its deadline, which also ends the list.
void Encoder::Impl::list_types(bool input,ULONGLONG deadline) const
{
    if (!diagnostics) return;
    const auto note=diagnostics->lists.add();
    if (!note) return;
    note->attempt=diagnostics->attempt;
    note->phase=diagnostics->phase;
    note->input=input;
    note->truncated=true;
    bool found=false;
    for (DWORD i=0;i<kTypeLimit;++i) {
        if (deadline && probe_over(deadline)) break; // Stays marked as truncated.
        ComPtr<IMFMediaType> type;
        note->end=input ? transform_->GetInputAvailableType(input_id_,i,type.GetAddressOf())
                        : transform_->GetOutputAvailableType(output_id_,i,type.GetAddressOf());
        if (FAILED(note->end) || !type) { note->truncated=false; break; }
        GUID subtype{};
        static_cast<void>(type->GetGUID(MF_MT_SUBTYPE,&subtype));
        if (note->count<note->subtypes.size()) note->subtypes[note->count]=fourcc(subtype);
        ++note->count;
        if (subtype==MFVideoFormat_Y210) ++note->y210;
        if (subtype==MFVideoFormat_P010) ++note->p010;
        if (subtype==MFVideoFormat_NV12) ++note->nv12;
        if (subtype==MFVideoFormat_HEVC) ++note->hevc;
        if (!found && subtype==(input ? input_subtype() : MFVideoFormat_HEVC)) {
            found=true;
            note_type(type.Get(),input ? TypeSource::available_input : TypeSource::available_output);
        }
    }
}

// omitted is an index into colors(), or -1 for the exact request.
void Encoder::Impl::test_type(bool input,IMFMediaType* exact,int omitted) const
{
    if (!diagnostics) return;
    ComPtr<IMFMediaType> type;
    HRESULT hr=MFCreateMediaType(type.GetAddressOf());
    if (SUCCEEDED(hr)) hr=exact->CopyAllItems(type.Get());
    if (SUCCEEDED(hr) && omitted>=0) hr=type->DeleteItem(colors()[static_cast<std::size_t>(omitted)].first);
    if (FAILED(hr)) { step("test_type_creation",hr); return; }
    hr=input ? transform_->SetInputType(input_id_,type.Get(),MFT_SET_TYPE_TEST_ONLY)
             : transform_->SetOutputType(output_id_,type.Get(),MFT_SET_TYPE_TEST_ONLY);
    if (const auto note=diagnostics->tests.add())
        *note={diagnostics->attempt,diagnostics->phase,input,omitted,hr};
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
    const auto got_input=step("get_current_input",
        transform_->GetInputCurrentType(input_id_,input.GetAddressOf()));
    const auto got_output=step("get_current_output",
        transform_->GetOutputCurrentType(output_id_,output.GetAddressOf()));
    if (SUCCEEDED(got_input) && input) note_type(input.Get(),TypeSource::current_input);
    if (SUCCEEDED(got_output) && output) note_type(output.Get(),TypeSource::current_output);
    if (FAILED(got_input) || FAILED(got_output) || !input || !output)
        return fail("negotiated_type_unavailable");
    bool input_color=false, output_color=false;
    if (const auto error=mismatch(input.Get(),input_subtype(),input_color)) return fail(error);
    if (const auto error=mismatch(output.Get(),MFVideoFormat_HEVC,output_color)) return fail(error);
    signal_.negotiated(output_color);
    // A contradiction here is held back until the first packet, so that the
    // stream's own statement is on record as well. It never passes.
    UINT32 stated=0;
    profile_conflict_=SUCCEEDED(output->GetUINT32(MF_MT_MPEG2_PROFILE,&stated)) &&
        stated && stated!=profile(); // 0 is "unknown".

    MFT_OUTPUT_STREAM_INFO info{};
    if (FAILED(step("output_stream_info",transform_->GetOutputStreamInfo(output_id_,&info))))
        return fail("output_stream_info");
    own_samples_=!(info.dwFlags&(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES|MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
    output_size_=info.cbSize;
    output_alignment_=info.cbAlignment;
    if (own_samples_ && (output_size_>kPacketLimit || output_alignment_>65536))
        return fail("output_buffer_limit");
    if (own_samples_ && !output_size_) return fail("output_stream_info");
    return true;
}

// Everything before the media types. Null, or the reason why it failed.
const char* Encoder::Impl::prepare(IMFActivate* activate)
{
    activate_=activate;
    if (FAILED(step("activate",activate_->ActivateObject(IID_PPV_ARGS(transform_.GetAddressOf())))))
        return "encoder_activation";

    ComPtr<IMFAttributes> attributes;
    if (FAILED(step("attributes",transform_->GetAttributes(attributes.GetAddressOf()))) || !attributes)
        return "encoder_attributes";
    UINT32 value=0;
    if (FAILED(activate_->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute,&value)) &&
        bad("hardware_url",attributes->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute,&value)))
        return "encoder_not_hardware";
    value=0;
    if (bad("async",attributes->GetUINT32(MF_TRANSFORM_ASYNC,&value)) || !value) return "encoder_not_async";
    if (bad("async_unlock",attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK,TRUE))) return "encoder_unlock";
    value=0;
    if (bad("d3d11_aware",attributes->GetUINT32(MF_SA_D3D11_AWARE,&value)) || !value) return "encoder_not_d3d11";

    const auto ids=transform_->GetStreamIDs(1,&input_id_,1,&output_id_);
    if (ids==E_NOTIMPL) input_id_=output_id_=0;
    else if (bad("stream_ids",ids)) return "encoder_streams";

    if (FAILED(step("set_device_manager",transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                    reinterpret_cast<ULONG_PTR>(manager_.Get())))))
        return "encoder_device_rejected";

    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(transform_.As(&codec))) {
        prefer(codec.Get(),0,CODECAPI_AVEncCommonRateControlMode,eAVEncCommonRateControlMode_CBR);
        prefer(codec.Get(),1,CODECAPI_AVEncCommonMeanBitRate,kBitrate);
        prefer(codec.Get(),2,CODECAPI_AVEncMPVGOPSize,kGop);
        prefer(codec.Get(),3,CODECAPI_AVEncMPVDefaultBPictureCount,0);
        prefer(codec.Get(),4,CODECAPI_AVLowLatencyMode,1,true);
    }
    return nullptr;
}

HRESULT Encoder::Impl::make_types(ComPtr<IMFMediaType>& output,ComPtr<IMFMediaType>& input) const
{
    HRESULT hr=MFCreateMediaType(output.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) hr=MFCreateMediaType(input.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) hr=describe(output.Get(),MFVideoFormat_HEVC);
    if (SUCCEEDED(hr)) hr=describe(input.Get(),input_subtype());
    if (SUCCEEDED(hr)) hr=output->SetUINT32(MF_MT_AVG_BITRATE,kBitrate);
    if (SUCCEEDED(hr)) hr=output->SetUINT32(MF_MT_MPEG2_PROFILE,profile());
    return hr;
}

bool Encoder::Impl::start(IMFActivate* activate,const DXGI_ADAPTER_DESC1& adapter)
{
    received_=header_checked_=profile_conflict_=false;
    rejected_=Rejected::none;
    format_changes_=0;
    signal_.reset(expected_sps(),diagnostics ? &diagnostics->sps : nullptr,
                  diagnostics ? diagnostics->attempt : -1);
    if (contradicts_adapter(activate,adapter)) return fail("encoder_adapter_mismatch");
    if (const auto error=prepare(activate)) return fail(error);

    // An encoder needs its output type first. Up to both results this is the
    // sequence of build 41. Diagnostic calls only follow it.
    ComPtr<IMFMediaType> output, input;
    if (bad("make_types",make_types(output,input))) return fail("media_type_creation");
    note_type(output.Get(),TypeSource::requested_output);
    note_type(input.Get(),TypeSource::requested_input);
    if (FAILED(step("set_output",transform_->SetOutputType(output_id_,output.Get(),0)))) {
        rejected_=Rejected::output;
        return fail(nv12_ ? "main8_unsupported" : p010_ ? "main10_unsupported" : "main422_10_unsupported");
    }
    if (FAILED(step("set_input",transform_->SetInputType(input_id_,input.Get(),0)))) {
        rejected_=Rejected::input;
        return fail(nv12_ ? "nv12_input_unsupported" : p010_ ? "p010_input_unsupported"
                                                             : "y210_input_unsupported");
    }
    list_types(true);
    test_type(true,input.Get(),-1);
    ComPtr<ICodecAPI> codec;
    if (SUCCEEDED(transform_.As(&codec))) {
        read_back(codec.Get(),0,CODECAPI_AVEncCommonRateControlMode);
        read_back(codec.Get(),1,CODECAPI_AVEncCommonMeanBitRate);
        read_back(codec.Get(),2,CODECAPI_AVEncMPVGOPSize);
        read_back(codec.Get(),3,CODECAPI_AVEncMPVDefaultBPictureCount);
        read_back(codec.Get(),4,CODECAPI_AVLowLatencyMode);
    }
    if (!verify_types() || !choose_binding()) return false;

    ComPtr<IMFMediaEventGenerator> generator;
    if (bad("event_generator",transform_.As(&generator))) return fail("encoder_events");
    events_=Make<Events>(wake_);
    if (!events_) return fail("out_of_memory");
    if (bad("begin_events",events_->start(generator.Get()))) return fail("encoder_events");
    if (FAILED(step("begin_streaming",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0))) ||
        FAILED(step("start_of_stream",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0))))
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
    if (bad("process_input",transform_->ProcessInput(input_id_,sample.Get(),0))) return fail("input_rejected");
    ++next_;
    return true;
}

bool Encoder::Impl::collect(std::vector<Encoded>& output)
{
    if (bad("event",events_->error())) return fail("encoder_event_error");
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
        if (bad("process_output",hr)) return fail("output_failed");
        if (!sample) return fail("output_sample_missing");
        if (!accept(sample.Get(),output)) return false;
    }
    return true;
}

// Encoders commonly do this once, to publish their sequence header. Accept it
// only if the new type still is what was requested.
bool Encoder::Impl::change_format()
{
    if (diagnostics) ++diagnostics->format_changes;
    if (++format_changes_>kMaxFormatChanges) return fail("format_change_limit");
    ComPtr<IMFMediaType> type;
    if (FAILED(step("get_offered_output",transform_->GetOutputAvailableType(output_id_,0,type.GetAddressOf()))) ||
        !type)
        return fail("format_change_unavailable");
    note_type(type.Get(),TypeSource::offered_output); // Before anything is filled in.
    bool complete=false;
    if (const auto error=mismatch(type.Get(),MFVideoFormat_HEVC,complete)) return fail(error);
    if (!complete && !diagnostics->fixed)
        for (const auto& [key,value] : colors())
            if (FAILED(type->SetUINT32(key,value))) return fail("format_change_rejected");
    if (FAILED(step("set_offered_output",transform_->SetOutputType(output_id_,type.Get(),0))))
        return fail("format_change_rejected");
    signal_.renew();
    stream_checked_=false;
    header_checked_=false;
    return verify_types();
}

// The observer is foreign code. An exception is its failure, not ours.
bool Encoder::Impl::observe(const uint8_t* data,unsigned size,unsigned index) const
{
    try { return !observer_ || observer_(data,size,index); }
    catch (...) { return false; }
}

// Checks every SPS of the packet, also behind the first coded slice.
const char* Encoder::Impl::scan(SpsSource source,const uint8_t* data,std::size_t size,bool& picture,bool& key,
                                NalCounts* counts)
{
    const char* error=nullptr;
    const auto result=scan_nals(data,size,picture,key,[&](const uint8_t* nal,std::size_t length) {
        error=signal_.add(source,nal,length);
        return !error;
    },counts);
    const bool stream=source==SpsSource::stream;
    switch (result) {
    case NalScan::ok: return nullptr;
    case NalScan::framing: return stream ? "packet_framing" : "sequence_header_framing";
    case NalScan::malformed: return stream ? "packet_malformed" : "sequence_header_malformed";
    case NalScan::rejected: break;
    }
    return error;
}

// The header of the media type is optional next to an SPS in the stream, but if
// there is one it must not say anything else.
const char* Encoder::Impl::check_sequence_header()
{
    header_checked_=true;
    ComPtr<IMFMediaType> type;
    if (FAILED(step("header_type",transform_->GetOutputCurrentType(output_id_,type.GetAddressOf()))) || !type)
        return "negotiated_type_unavailable";
    UINT8* blob=nullptr;
    UINT32 size=0;
    const auto found=step("header_size",type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER,&size));
    if (found==MF_E_ATTRIBUTENOTFOUND || (SUCCEEDED(found) && !size))
        return signal_.verified() ? nullptr : "sps_missing";
    if (FAILED(found) || size>kHeaderLimit ||
        FAILED(step("header_read",type->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER,&blob,&size))))
        return "sequence_header_unreadable";
    const std::unique_ptr<UINT8,decltype(&CoTaskMemFree)> owned(blob,CoTaskMemFree);
    bool picture=false, key=false;
    if (const auto error=scan(SpsSource::header,blob,size,picture,key)) return error;
    return signal_.verified() ? nullptr : "sps_missing";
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
        NalCounts sets;
        if (const auto error=scan(SpsSource::stream,lock.data,lock.size,picture,packet.key,&sets)) {
            // Put the other source on record too. It cannot change the result.
            if (!header_checked_) static_cast<void>(check_sequence_header());
            return fail(error);
        }
        if (!picture) return fail("packet_without_picture");
        stream_checked_=stream_checked_ || sets.prefix_sps;
        if (diagnostics->fixed && !stream_checked_) return fail("inband_sps_missing");
        packet.bytes=lock.size;
        if (!header_checked_ || !signal_.verified())
            if (const auto error=check_sequence_header()) return fail(error);
        if (profile_conflict_) return fail("negotiated_profile_mismatch");
        if (!received_ && !packet.key) return fail("first_packet_not_key");
        received_=true;
        if (diagnostics) {
            ++diagnostics->packets;
            diagnostics->keys+=packet.key;
            if (packet.key) {
                diagnostics->key_sets.vps+=sets.vps!=0;
                diagnostics->key_sets.sps+=sets.sps!=0;
                diagnostics->key_sets.pps+=sets.pps!=0;
            }
        }
        packet.observed=std::chrono::steady_clock::now();
        if (!observe(lock.data,packet.bytes,packet.index)) return fail("packet_observer_failed");
    }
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
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(kDrainMs);
    const auto begin=GetTickCount64();
    const auto expired=[&] { return std::chrono::steady_clock::now()>=deadline; };
    if (bad("end_of_stream",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,input_id_)))
        return fail("drain_rejected");
    if (expired()) return fail("drain_timeout");
    if (bad("drain",transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0)))
        return fail("drain_rejected");
    auto progress=begin;
    for (;;) {
        if (expired()) return fail("drain_timeout");
        const auto before=pending_.size();
        if (!collect(output)) return false;
        if (expired()) return fail("drain_timeout");
        if (events_->drained()) break;
        if (pending_.size()!=before) progress=GetTickCount64();
        if (!wait(std::min(progress+kWaitMs,begin+kDrainMs)) &&
            !events_->drained())
            return fail("drain_timeout");
    }
    if (!pending_.empty()) return fail("packet_missing");
    if (diagnostics->fixed && !stream_checked_) return fail("inband_sps_missing");
    // A format change without a packet after it has not been checked yet.
    if (!header_checked_ || !signal_.verified())
        if (const auto error=check_sequence_header()) return fail(error);
    if (bad("end_streaming",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING,0)))
        return fail("end_streaming_failed");
    if (bad("event",events_->error())) return fail("encoder_event_error");
    if (device_lost()) return fail("device_removed");
    if (expired()) return fail("drain_timeout");
    status_="ok";
    if (diagnostics) {
        diagnostics->status=status_;
        if (const auto note=diagnostics->current()) note->status=status_;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Fixed keys, numbers and our own tokens. No names, paths, identifiers of a
// device instance, header bytes or driver messages. See docs/hevc-fields.md.

namespace {

template <class... Values> void print(std::ostream& out,const char* format,Values... values)
{
    std::array<char,256> text{};
    const int size=std::snprintf(text.data(),text.size(),format,values...);
    if (size>0 && static_cast<std::size_t>(size)<text.size()) out.write(text.data(),size);
}

unsigned long hex(HRESULT hr) { return static_cast<unsigned long>(hr); }

void print_types(std::ostream& out,const Diagnostics& d)
{
    for (std::size_t n=0;n<d.types.size;++n) {
        const auto& type=d.types.items[n];
        for (std::size_t i=0;i<kTypeFieldCount;++i) {
            const auto& field=kTypeFields[i];
            const auto& value=type.values[i];
            print(out,"# mft_type_%s\t%u\t%d\t%d\t%d\t0x%08lX",field.name,static_cast<unsigned>(n),
                  type.attempt,type.phase,static_cast<int>(type.source),hex(value.hr));
            const bool known=SUCCEEDED(value.hr);
            const auto high=static_cast<unsigned long>(value.value>>32);
            const auto low=static_cast<unsigned long>(value.value&0xffffffffu);
            if (!known) print(out,"\t-1\t-1\n");
            else if (field.kind==Kind::pair) print(out,"\t%lu\t%lu\n",high,low);
            else if (field.kind==Kind::guid) print(out,"\t0x%08lX\t-1\n",low);
            else print(out,"\t%lu\t%d\n",low,hevc_code(*field.key,value.value));
        }
    }
    for (std::size_t n=0;n<d.lists.size;++n) {
        const auto& list=d.lists.items[n];
        print(out,"# mft_available\t%d\t%d\t%d\t%u\t%d\t0x%08lX\t%u\t%u\t%u\t%u\n",list.attempt,list.phase,
              int{list.input},list.count,int{list.truncated},hex(list.end),list.y210,list.p010,list.nv12,list.hevc);
        print(out,"# mft_available_subtypes\t%d\t%d\t%d",list.attempt,list.phase,int{list.input});
        for (std::size_t i=0;i<list.count && i<list.subtypes.size();++i)
            print(out,"\t0x%08lX",static_cast<unsigned long>(list.subtypes[i]));
        print(out,"\n");
    }
}

// AC-165. Verdicts are 1 same, 0 different, -1 unknown.
void print_candidate(std::ostream& out,const Diagnostics& d)
{
    if (!d.fixed) return; // The report of the earlier commands stays as it was.
    const auto& c=d.candidate;
    print(out,"# mft_candidate\t%d\t%u\t%u\t%d\t%u\t%u\t%d\n",c.ordinal,c.first,c.second,
          static_cast<int>(c.stable),c.same_pairs,c.unknown_pairs,static_cast<int>(c.inventory));
    for (std::size_t i=0;i<c.compared;++i)
        print(out,"# mft_candidate_relation\t%d\t%u\t%d\t%d\t%d\n",c.ordinal,static_cast<unsigned>(i),
              static_cast<int>(c.others[i].component),static_cast<int>(c.others[i].url),
              static_cast<int>(c.others[i].overall));
    print(out,"# hevc_key_sets\t%u\t%u\t%u\t%u\n",d.keys,d.key_sets.vps,d.key_sets.sps,d.key_sets.pps);
}

// Returns the evidence: 1 from the stream, 2 from the sequence header, or -1 if
// anything was rejected.
int print_sps(std::ostream& out,const SpsLog& log)
{
    int evidence=0;
    bool rejected=log.dropped!=0;
    for (std::size_t n=0;n<log.size;++n) {
        const auto& record=log.records[n];
        const auto& s=record.sps;
        const auto id=static_cast<unsigned>(n);
        const bool profile=s.stage>=SpsStage::profile, picture=s.stage>=SpsStage::picture,
                   color=s.stage>=SpsStage::color, signal=color && s.signal, described=color && s.described;
        const auto number=[](bool known,uint64_t value) { return known ? static_cast<long long>(value) : -1LL; };
        if (record.token) rejected=true;
        else evidence|=record.source==SpsSource::stream ? 1 : 2;
        print(out,"# hevc_sps\t%u\t%d\t%d\t%u\t%d\t%d\t%s\n",id,record.attempt,static_cast<int>(record.source),
              record.count,static_cast<int>(record.parse),static_cast<int>(s.stage),record.token ? record.token : "ok");
        print(out,"# hevc_sps_format\t%u\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\n",id,number(profile,s.profile),
              number(profile,s.compatible),number(picture,s.chroma),number(picture,s.width),number(picture,s.height),
              number(picture,s.luma_depth),number(picture,s.chroma_depth));
        print(out,"# hevc_sps_color\t%u\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\n",id,number(color,s.vui),
              number(color,s.signal),number(color,s.described),number(signal,s.full_range),
              number(described,s.primaries),number(described,s.transfer),number(described,s.matrix));
        const auto verdict=[&](ColorField field) { return color ? static_cast<int>(field) : -1; };
        print(out,"# hevc_sps_verdict\t%u\t%d\t%d\t%d\t%d\n",id,verdict(record.color.range),
              verdict(record.color.primaries),verdict(record.color.transfer),verdict(record.color.matrix));
    }
    return rejected ? -1 : evidence;
}

} // namespace

bool write_hevc_diagnostics(std::ostream& out)
{
    print(out,"# hevc_diagnostics\t1\t%d\n",int{diagnostics!=nullptr});
    if (!diagnostics) return false;
    const auto& d=*diagnostics;
    print(out,"# hevc_request\t%d\t%d\t%d\t%d\n",int{d.hdr},d.p010 ? 420 : 422,d.nv12 ? 8 : 10,
          d.nv12 ? 1 : d.p010 ? 2 : 4);
    print(out,"# hevc_status\t%s\n",d.status);
    print(out,"# mft_enumeration\t0x%08lX\t%u\n",hex(d.enumeration),d.found);
    print_candidate(out,d);
    for (std::size_t n=0;n<d.attempts.size;++n) {
        const auto& attempt=d.attempts.items[n];
        const auto id=static_cast<unsigned>(n);
        print(out,"# mft_attempt\t%u\t%d\t%ld\t%d\t%s\n",id,attempt.luid,attempt.vendor,
              int{attempt.codec_api},attempt.status);
        if (attempt.codec_api)
            for (std::size_t i=0;i<kCodecCount;++i) {
                const auto& codec=attempt.codec[i];
                print(out,"# mft_codec_%s\t%u\t0x%08lX\t0x%08lX\t%lld\n",kCodecNames[i],id,hex(codec.set),
                      hex(codec.get),SUCCEEDED(codec.get) ? static_cast<long long>(codec.value) : -1LL);
            }
    }
    for (std::size_t n=0;n<d.steps.size;++n) {
        const auto& note=d.steps.items[n];
        print(out,"# mft_step_%s\t%u\t%d\t%d\t0x%08lX\n",note.name,static_cast<unsigned>(n),note.attempt,
              note.phase,hex(note.hr));
    }
    for (std::size_t n=0;n<d.tests.size;++n) {
        const auto& test=d.tests.items[n];
        print(out,"# mft_test\t%d\t%d\t%d\t%d\t0x%08lX\n",test.attempt,test.phase,int{test.input},test.omitted,
              hex(test.hr));
    }
    print_types(out,d);
    const int evidence=print_sps(out,d.sps);
    print(out,"# hevc_signal_evidence\t%d\n",evidence);
    print(out,"# hevc_packets\t%u\t%u\t%u\n",d.packets,d.keys,d.format_changes);
    print(out,"# hevc_dropped\t%u\t%u\t%u\t%u\t%u\t%u\n",d.attempts.dropped,d.steps.dropped,d.types.dropped,
          d.lists.dropped,d.tests.dropped,d.sps.dropped);
    return d.complete();
}

// ---------------------------------------------------------------------------
// Only allocation can throw here. Every failure releases the encoder at once
// and keeps its status.

Encoder::Encoder() : impl_(new(std::nothrow) Impl) {}
Encoder::~Encoder()=default;

void Encoder::start_timing(std::chrono::steady_clock::time_point origin) {
    if (impl_) impl_->start_timing(origin);
}
void* Encoder::wake_event() const { return impl_ ? impl_->wake_event() : nullptr; }
bool Encoder::poll(std::vector<Encoded>& output) {
    if (!impl_) return false;
    try { return impl_->poll(output); }
    catch (...) { return impl_->fail("out_of_memory"); }
}

bool Encoder::open(ID3D11Device* device,bool hdr,bool p010,bool nv12,int candidate,PacketObserver observer)
{
    if (!impl_) return false;
    bool good=false;
    try { good=impl_->open(device,hdr,p010,nv12,candidate,observer); }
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
