// AC-166. See compression_pixels.hpp.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "compression_pixels.hpp"
#include "pixel_metrics.hpp"

#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <ostream>
#include <utility>
#include <vector>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

namespace fr41 {
namespace {

using Microsoft::WRL::ComPtr;

constexpr unsigned kSampleLimit=16u<<20;  // Same as the encoder's packet limit.
constexpr DWORD kPictureLimit=32u<<20;
constexpr ULONGLONG kReadbackMs=500;
constexpr ULONGLONG kDecodeMs=5000;       // Checked between calls.
constexpr UINT32 kMaxDecoders=4;
constexpr DWORD kTypeLimit=64;
constexpr unsigned kMaxFormatChanges=4;
constexpr unsigned kMaxOutputCalls=32;

struct Step { const char* name=""; HRESULT hr=S_OK; };

struct State {
    unsigned depth=10;
    bool reference=false, sampled=false;
    unsigned packets=0;
    const char* error=nullptr; // The first one is final.
    pixel::Planes input;
    std::vector<std::uint8_t> sample;

    std::array<Step,128> steps{};
    std::size_t step_count=0;
    unsigned steps_dropped=0;
    unsigned found=0, pictures=0, changes=0;
    int used=-1;
    UINT32 frame_width=0, frame_height=0;

    bool fail(const char* token) {
        if (!error) error=token;
        return false;
    }
    HRESULT step(const char* name,HRESULT hr) {
        if (step_count<steps.size()) steps[step_count++]={name,hr};
        else ++steps_dropped;
        return hr;
    }
    bool bad(const char* name,HRESULT hr) { return FAILED(step(name,hr)); }
};
std::unique_ptr<State> state;

// ---------------------------------------------------------------------------
// Reference.

// An upload has no result of its own. A silent failure would later look like
// a coding error, so compare the texture with what was written.
const char* verify_upload(State& s,ID3D11Device* device,ID3D11DeviceContext* context,
                          ID3D11Texture2D* texture,D3D11_TEXTURE2D_DESC desc,
                          const std::vector<std::uint8_t>& bytes,std::size_t pitch)
{
    desc.Usage=D3D11_USAGE_STAGING;
    desc.BindFlags=0;
    desc.MiscFlags=0;
    desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (s.bad("staging",device->CreateTexture2D(&desc,nullptr,staging.GetAddressOf())))
        return "reference_readback";
    context->CopyResource(staging.Get(),texture);
    context->Flush();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const auto deadline=GetTickCount64()+kReadbackMs;
    HRESULT hr;
    while ((hr=context->Map(staging.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&mapped))==
           DXGI_ERROR_WAS_STILL_DRAWING) {
        if (GetTickCount64()>=deadline) return "reference_timeout";
        Sleep(1);
    }
    if (s.bad("map",hr)) return "reference_readback";
    bool same=mapped.pData && mapped.RowPitch>=pitch;
    const auto data=static_cast<const std::uint8_t*>(mapped.pData);
    // The chroma rows follow the luma rows with the same pitch.
    for (std::size_t row=0;same && row<std::size_t{pixel::height}+pixel::chroma_height;++row)
        same=!std::memcmp(data+row*mapped.RowPitch,bytes.data()+row*pitch,pitch);
    context->Unmap(staging.Get(),0);
    return same ? nullptr : "reference_upload_mismatch";
}

const char* upload(State& s,ID3D11Texture2D* texture,unsigned index)
{
    if (!texture) return "reference_texture_missing";
    if (index && !s.reference) return "reference_order";
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Width!=pixel::width || desc.Height!=pixel::height || desc.MipLevels!=1 || desc.ArraySize!=1 ||
        desc.SampleDesc.Count!=1 || desc.Usage!=D3D11_USAGE_DEFAULT ||
        desc.Format!=(s.depth==8 ? DXGI_FORMAT_NV12 : DXGI_FORMAT_P010))
        return "reference_texture_mismatch";
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    texture->GetDevice(device.GetAddressOf());
    device->GetImmediateContext(context.GetAddressOf());

    if (!s.reference) pixel::make_input(s.input,s.depth);
    const auto bytes=pixel::pack(s.input,s.depth);
    const auto pitch=pixel::width*pixel::sample_bytes(s.depth);
    context->UpdateSubresource(texture,0,nullptr,bytes.data(),static_cast<UINT>(pitch),
                               static_cast<UINT>(bytes.size()));
    if (!s.reference) {
        if (const auto error=verify_upload(s,device.Get(),context.Get(),texture,desc,bytes,pitch))
            return error;
        s.reference=true;
    }
    return s.bad("device_state",device->GetDeviceRemovedReason()) ? "reference_device_removed" : nullptr;
}

// ---------------------------------------------------------------------------
// Decoder. Only what is installed already. Without a D3D manager it decodes in
// software and stays independent of the GPU that encoded the picture. HEVC
// decoding is exactly specified, so the choice of the decoder cannot change a
// correct result.

struct Platform {
    HRESULT hr=MFStartup(MF_VERSION,MFSTARTUP_LITE);
    Platform()=default;
    Platform(const Platform&)=delete;
    Platform& operator=(const Platform&)=delete;
    ~Platform() { if (SUCCEEDED(hr)) MFShutdown(); }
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

class Decoder {
public:
    Decoder(State& s,IMFActivate* activate) : s_(s), activate_(activate) {}
    ~Decoder() {
        transform_.Reset();
        activate_->ShutdownObject();
    }
    Decoder(const Decoder&)=delete;
    Decoder& operator=(const Decoder&)=delete;

    const char* open();
    const char* decode(pixel::Planes& out);

private:
    const GUID& wanted() const { return s_.depth==8 ? MFVideoFormat_NV12 : MFVideoFormat_P010; }
    const char* choose_output(bool strict);
    const char* pull(pixel::Planes& out,ULONGLONG deadline);
    const char* read(IMFSample* sample,pixel::Planes& out);

    State& s_;
    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> transform_;
    DWORD input_=0, output_=0;
    MFT_OUTPUT_STREAM_INFO info_{};
};

const char* Decoder::open()
{
    if (s_.bad("activate",activate_->ActivateObject(IID_PPV_ARGS(transform_.GetAddressOf()))))
        return "decoder_activation";
    ComPtr<IMFAttributes> attributes;
    UINT32 async=0;
    if (SUCCEEDED(transform_->GetAttributes(attributes.GetAddressOf())) && attributes &&
        SUCCEEDED(attributes->GetUINT32(MF_TRANSFORM_ASYNC,&async)) && async)
        return "decoder_async";
    const auto ids=transform_->GetStreamIDs(1,&input_,1,&output_);
    if (ids==E_NOTIMPL) input_=output_=0;
    else if (s_.bad("stream_ids",ids)) return "decoder_streams";

    // No profile and no colour. The stream has to speak for itself.
    ComPtr<IMFMediaType> type;
    HRESULT hr=MFCreateMediaType(type.GetAddressOf());
    if (SUCCEEDED(hr)) hr=type->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video);
    if (SUCCEEDED(hr)) hr=type->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_HEVC);
    if (SUCCEEDED(hr)) hr=MFSetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,pixel::width,pixel::height);
    if (SUCCEEDED(hr)) hr=MFSetAttributeRatio(type.Get(),MF_MT_FRAME_RATE,60,1);
    if (SUCCEEDED(hr)) hr=MFSetAttributeRatio(type.Get(),MF_MT_PIXEL_ASPECT_RATIO,1,1);
    if (SUCCEEDED(hr)) hr=type->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive);
    if (s_.bad("input_type",hr)) return "decoder_media_type";
    if (s_.bad("set_input",transform_->SetInputType(input_,type.Get(),0))) return "decoder_input_unsupported";
    return choose_output(false);
}

// Before the stream is known a decoder may offer 8 bits only. That type is
// provisional: read() accepts a picture in the exact format alone.
const char* Decoder::choose_output(bool strict)
{
    ComPtr<IMFMediaType> choice;
    for (DWORD i=0;i<kTypeLimit;++i) {
        ComPtr<IMFMediaType> type;
        GUID subtype{};
        if (FAILED(transform_->GetOutputAvailableType(output_,i,type.GetAddressOf())) || !type) break;
        const bool exact=SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE,&subtype)) && subtype==wanted();
        if (exact || (!strict && !choice)) choice=type;
        if (exact) break;
    }
    if (!choice) return "decoder_output_unsupported";
    if (s_.bad("set_output",transform_->SetOutputType(output_,choice.Get(),0))) return "decoder_output_rejected";
    if (s_.bad("output_stream_info",transform_->GetOutputStreamInfo(output_,&info_)))
        return "decoder_output_info";
    return nullptr;
}

const char* Decoder::decode(pixel::Planes& out)
{
    const auto deadline=GetTickCount64()+kDecodeMs;
    const auto size=static_cast<DWORD>(s_.sample.size());
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFSample> sample;
    if (s_.bad("input_buffer",MFCreateMemoryBuffer(size,buffer.GetAddressOf())) ||
        s_.bad("input_sample",MFCreateSample(sample.GetAddressOf())))
        return "decoder_input_memory";
    BYTE* data=nullptr;
    if (s_.bad("input_lock",buffer->Lock(&data,nullptr,nullptr)) || !data) return "decoder_input_memory";
    std::memcpy(data,s_.sample.data(),size);
    HRESULT hr=buffer->Unlock();
    if (SUCCEEDED(hr)) hr=buffer->SetCurrentLength(size);
    if (SUCCEEDED(hr)) hr=sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr=sample->SetSampleTime(0);
    if (SUCCEEDED(hr)) hr=sample->SetSampleDuration(166'667);
    if (SUCCEEDED(hr)) hr=sample->SetUINT32(MFSampleExtension_CleanPoint,TRUE);
    if (s_.bad("input_setup",hr)) return "decoder_input_memory";

    // The notifications are optional for a decoder, so they are only recorded.
    s_.step("begin_streaming",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0));
    s_.step("start_of_stream",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0));
    if (s_.bad("process_input",transform_->ProcessInput(input_,sample.Get(),0))) return "decoder_input_rejected";
    // A new format is usually announced here. Settle it before the drain.
    if (const auto error=pull(out,deadline)) return error;
    s_.step("end_of_stream",transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,input_));
    if (s_.bad("drain",transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0))) return "decoder_drain";
    if (const auto error=pull(out,deadline)) return error;
    return s_.pictures==1 ? nullptr : "decoder_no_picture";
}

// Takes everything that is ready. Null once the decoder wants more input.
const char* Decoder::pull(pixel::Planes& out,ULONGLONG deadline)
{
    for (unsigned call=0;call<kMaxOutputCalls;++call) {
        if (GetTickCount64()>=deadline) return "decoder_timeout";
        ComPtr<IMFSample> sample;
        if (!(info_.dwFlags&(MFT_OUTPUT_STREAM_PROVIDES_SAMPLES|MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            if (!info_.cbSize || info_.cbSize>kPictureLimit || info_.cbAlignment>65536)
                return "decoder_buffer_limit";
            ComPtr<IMFMediaBuffer> buffer;
            const DWORD alignment=info_.cbAlignment ? info_.cbAlignment-1 : 0;
            HRESULT hr=MFCreateSample(sample.GetAddressOf());
            if (SUCCEEDED(hr)) hr=MFCreateAlignedMemoryBuffer(info_.cbSize,alignment,buffer.GetAddressOf());
            if (SUCCEEDED(hr)) hr=sample->AddBuffer(buffer.Get());
            if (s_.bad("output_sample",hr)) return "decoder_output_memory";
        }
        MFT_OUTPUT_DATA_BUFFER data{};
        data.dwStreamID=output_;
        data.pSample=sample.Get();
        DWORD status=0;
        const auto hr=s_.step("process_output",transform_->ProcessOutput(0,1,&data,&status));
        if (data.pEvents) data.pEvents->Release();
        // A sample provided by the decoder comes with a reference.
        if (data.pSample && data.pSample!=sample.Get()) sample.Attach(data.pSample);

        if (hr==MF_E_TRANSFORM_NEED_MORE_INPUT) return nullptr;
        if (hr==MF_E_TRANSFORM_STREAM_CHANGE) {
            if (++s_.changes>kMaxFormatChanges) return "decoder_format_changes";
            if (const auto error=choose_output(true)) return error;
            continue;
        }
        if (FAILED(hr)) return "decoder_output_failed";
        if ((data.dwStatus&MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE)==MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) continue;
        if (!sample) return "decoder_sample_missing";
        if (++s_.pictures>1) return "decoder_extra_picture";
        if (const auto error=read(sample.Get(),out)) return error;
    }
    return "decoder_output_limit";
}

const char* Decoder::read(IMFSample* sample,pixel::Planes& out)
{
    UINT32 corrupt=0;
    if (SUCCEEDED(sample->GetUINT32(MFSampleExtension_FrameCorruption,&corrupt)) && corrupt)
        return "decoder_corrupt_picture";

    ComPtr<IMFMediaType> type;
    GUID subtype{};
    if (s_.bad("current_output",transform_->GetOutputCurrentType(output_,type.GetAddressOf())) || !type ||
        s_.bad("output_size",MFGetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,&s_.frame_width,&s_.frame_height)))
        return "decoder_type_unavailable";
    if (FAILED(type->GetGUID(MF_MT_SUBTYPE,&subtype)) || subtype!=wanted()) return "decoder_format_mismatch";

    // Without an aperture the whole frame is the picture.
    pixel::Layout layout;
    layout.frame_width=s_.frame_width;
    layout.frame_height=s_.frame_height;
    MFVideoArea area{};
    UINT32 size=0;
    const auto found=type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,reinterpret_cast<UINT8*>(&area),
                                   sizeof(area),&size);
    if (found==MF_E_ATTRIBUTENOTFOUND) {
        area.Area.cx=static_cast<LONG>(s_.frame_width);
        area.Area.cy=static_cast<LONG>(s_.frame_height);
    } else if (s_.bad("aperture",found) || size!=sizeof(area)) {
        return "decoder_geometry";
    }
    if (area.Area.cx!=static_cast<LONG>(pixel::width) || area.Area.cy!=static_cast<LONG>(pixel::height) ||
        area.OffsetX.fract || area.OffsetY.fract || area.OffsetX.value<0 || area.OffsetY.value<0)
        return "decoder_geometry";
    layout.left=static_cast<unsigned>(area.OffsetX.value);
    layout.top=static_cast<unsigned>(area.OffsetY.value);

    ComPtr<IMFMediaBuffer> buffer;
    if (s_.bad("picture_buffer",sample->ConvertToContiguousBuffer(buffer.GetAddressOf())))
        return "decoder_picture_buffer";
    layout.stride=layout.frame_width*pixel::sample_bytes(s_.depth);
    ComPtr<IMF2DBuffer> planar;
    if (SUCCEEDED(buffer.As(&planar))) {
        // Its contiguous form is defined to have no padding between rows.
        DWORD length=0;
        if (s_.bad("picture_length",planar->GetContiguousLength(&length)) || !length || length>kPictureLimit)
            return "decoder_picture_buffer";
        std::vector<std::uint8_t> bytes(length);
        if (s_.bad("picture_copy",planar->ContiguousCopyTo(bytes.data(),length))) return "decoder_picture_buffer";
        return pixel::unpack(bytes.data(),bytes.size(),layout,s_.depth,out);
    }
    UINT32 stride=0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE,&stride)) && stride) {
        if (static_cast<INT32>(stride)<0) return "decoder_layout";
        layout.stride=stride;
    }
    BYTE* data=nullptr;
    DWORD length=0;
    if (s_.bad("picture_lock",buffer->Lock(&data,nullptr,&length))) return "decoder_picture_buffer";
    struct Unlock {
        IMFMediaBuffer* buffer;
        ~Unlock() { buffer->Unlock(); }
    } const unlock{buffer.Get()};
    return pixel::unpack(data,length,layout,s_.depth,out);
}

const char* decode(State& s,pixel::Planes& out)
{
    // Delay loaded, absent on some editions. Stays loaded, as for the encoder.
    if (!LoadLibraryExW(L"mfplat.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32)) return "decoder_platform_missing";
    const Platform platform; // Outlives every object below.
    if (s.bad("startup",platform.hr)) return "decoder_startup";

    ActivateList list;
    const MFT_REGISTER_TYPE_INFO input{MFMediaType_Video,MFVideoFormat_HEVC};
    if (s.bad("enumerate",MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,MFT_ENUM_FLAG_SYNCMFT|MFT_ENUM_FLAG_SORTANDFILTER,
                                    &input,nullptr,&list.items,&list.count)))
        return "decoder_enumeration";
    s.found=list.count;
    const char* error="decoder_not_installed";
    for (UINT32 i=0;i<list.count && i<kMaxDecoders;++i) {
        if (!list.items[i]) continue;
        Decoder decoder(s,list.items[i]);
        error=decoder.open();
        if (error) continue;
        // Once it has taken the types, its outcome counts. No second opinion.
        s.used=static_cast<int>(i);
        return decoder.decode(out);
    }
    return error;
}

// ---------------------------------------------------------------------------
// Report. Fixed tokens and numbers only.

template <class... Values> void print(std::ostream& out,const char* format,Values... values)
{
    std::array<char,320> text{};
    const int size=std::snprintf(text.data(),text.size(),format,values...);
    if (size>0 && static_cast<std::size_t>(size)<text.size()) out.write(text.data(),size);
    else out.setstate(std::ios_base::failbit); // Never a silently missing line.
}

void print_errors(std::ostream& out,const pixel::Report& report,unsigned depth,bool decoded)
{
    static constexpr const char* names[pixel::stage_count]={"subsample","depth","conversion","codec"};
    const auto number=[](std::uint64_t value) { return static_cast<unsigned long long>(value); };
    for (unsigned stage=0;stage<pixel::stage_count;++stage) {
        if (stage==pixel::codec && !decoded) continue;
        for (unsigned region=0;region<pixel::region_count;++region)
            for (unsigned component=0;component<pixel::component_count;++component) {
                const auto& e=report.errors[stage][region][component];
                print(out,"# pixel_error_%s\t%u\t%u\t%u\t%llu\t%llu\t%lld\t%llu\t%llu\t%u\t%u\t%llu\n",
                      names[stage],region,component,stage==pixel::codec ? depth : 10u,number(e.count),
                      number(e.different),static_cast<long long>(e.sum),number(e.absolute),number(e.squares),
                      e.percentile(99),e.maximum,number(e.clipped));
            }
    }
}

} // namespace

void pixel_begin(bool nv12)
{
    state.reset();
    state.reset(new(std::nothrow) State);
    if (state) state->depth=nv12 ? 8 : 10;
}

bool pixel_reference(ID3D11Texture2D* planar,unsigned index)
{
    if (!state) return false;
    try {
        const auto error=upload(*state,planar,index);
        return error ? state->fail(error) : true;
    } catch (...) {
        return state->fail("pixel_out_of_memory");
    }
}

bool pixel_packet(const unsigned char* data,unsigned bytes,unsigned index)
{
    if (!state || !data || !bytes) return false;
    auto& s=*state;
    ++s.packets;
    if (index || s.sampled) return true;
    s.sampled=true;
    if (bytes>kSampleLimit) {
        s.fail("sample_size");
        return true;
    }
    try {
        if (const auto error=pixel::inspect_idr(data,bytes,s.depth)) s.fail(error);
        else s.sample.assign(data,data+bytes);
    } catch (...) {
        s.fail("pixel_out_of_memory");
    }
    return true;
}

bool pixel_compare(std::ostream& out)
{
    if (!state) {
        print(out,"# pixel_status\t%s\n# pixel_quality\t-1\n","pixel_not_begun");
        return false;
    }
    auto& s=*state;
    std::unique_ptr<pixel::Report> report;
    bool decoded=false;
    try {
        if (!s.reference) s.fail("reference_missing");
        else if (s.sample.empty()) s.fail("sample_missing");
        pixel::Planes planes;
        if (!s.error) {
            if (const auto error=decode(s,planes)) s.fail(error);
            else decoded=true;
        }
        // The conversion is known even if nothing could be decoded.
        if (s.reference) {
            auto measured=std::make_unique<pixel::Report>();
            pixel::measure(s.input,decoded ? &planes : nullptr,s.depth,*measured);
            report=std::move(measured);
        }
    } catch (...) {
        s.fail("pixel_out_of_memory");
    }
    if (s.steps_dropped) s.fail("pixel_record_incomplete");

    print(out,"# pixel_status\t%s\n",s.error ? s.error : "ok");
    print(out,"# pixel_request\t%u\t420\n",s.depth);
    print(out,"# pixel_sample\t%u\t%llu\n",s.packets,static_cast<unsigned long long>(s.sample.size()));
    print(out,"# pixel_decoder\t%u\t%d\t%u\t%u\t%lu\t%lu\n",s.found,s.used,s.pictures,s.changes,
          static_cast<unsigned long>(s.frame_width),static_cast<unsigned long>(s.frame_height));
    for (std::size_t i=0;i<s.step_count;++i)
        print(out,"# pixel_step_%s\t%u\t0x%08lX\n",s.steps[i].name,static_cast<unsigned>(i),
              static_cast<unsigned long>(s.steps[i].hr));
    if (report) print_errors(out,*report,s.depth,decoded);
    print(out,"# pixel_quality\t%d\n",-1);
    return !s.error && report && decoded && out.good();
}

} // namespace fr41
