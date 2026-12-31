#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "compression_vpl.hpp"
#include "vpl_decision.hpp"
#include "vpl_trace.hpp"

#include <windows.h>
#include <cfgmgr32.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#define MFX_DEPRECATED_OFF // No legacy function is used. Does not affect the ABI.
#include "../third_party/vpl/mfxvideo.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <new>
#include <ostream>
#include <string_view>

namespace fr41 {
namespace {

using Microsoft::WRL::ComPtr;
using vpl::Field;
using vpl::Need;

static_assert(sizeof(void*)==8,"libmfx64-gen.dll needs a 64-bit process");
static_assert(sizeof(LUID)==sizeof(mfxExtendedDeviceId::DeviceLUID));
static_assert(vpl::status_none==MFX_ERR_NONE && vpl::status_unsupported==MFX_ERR_UNSUPPORTED &&
              vpl::status_device_lost==MFX_ERR_DEVICE_LOST &&
              vpl::status_incompatible==MFX_ERR_INCOMPATIBLE_VIDEO_PARAM &&
              vpl::status_invalid==MFX_ERR_INVALID_VIDEO_PARAM &&
              vpl::status_device_failed==MFX_ERR_DEVICE_FAILED &&
              vpl::status_gpu_hang==MFX_ERR_GPU_HANG &&
              vpl::warning_partial==MFX_WRN_PARTIAL_ACCELERATION &&
              vpl::warning_incompatible==MFX_WRN_INCOMPATIBLE_VIDEO_PARAM);
static_assert(vpl::media_integrated==static_cast<std::uint32_t>(MFX_MEDIA_INTEGRATED) &&
              vpl::media_discrete==static_cast<std::uint32_t>(MFX_MEDIA_DISCRETE) &&
              vpl::media_unknown==static_cast<std::uint32_t>(MFX_MEDIA_UNKNOWN));

constexpr mfxU16 kWidth=1920, kHeight=1200, kRate=60, kGop=60;
constexpr mfxU16 kKbps=50'000, kMultiplier=2; // 100 Mbps does not fit 16 bits.
constexpr wchar_t kLibrary[]=L"\\libmfx64-gen.dll";
constexpr std::size_t kPath=512;
constexpr mfxU32 kMaxImplementations=16;
constexpr std::size_t kMaxFields=40, kMaxValues=32;

// --- Diagnostics ------------------------------------------------------------

struct Value { const char* name=nullptr; long long value=0; };

struct Pass {
    bool ran=false;
    int status=0;
    std::size_t count=0;
    Field fields[kMaxFields]{};

    void add(const char* name,std::uint64_t requested,std::uint64_t returned,Need need) {
        if (count<kMaxFields) fields[count++]={name,requested,returned,need};
    }
    vpl::Changes changes() const { return vpl::count_changes(fields,count); }
};

struct State {
    bool release_failed=false, unload_failed=false;
    std::size_t count=0;
    Value values[kMaxValues]{};
    Pass passes[2]{}; // The real request, then the same one without color.
};

constinit State state{};

void note(const char* name,long long value)
{
    if (state.count<kMaxValues) state.values[state.count++]={name,value};
}

// AC-167. Straight to the handle, past any buffer of this process.
struct Stderr {
    HANDLE handle=nullptr;

    bool open() noexcept {
        handle=GetStdHandle(STD_ERROR_HANDLE);
        return handle && handle!=INVALID_HANDLE_VALUE && GetFileType(handle)!=FILE_TYPE_UNKNOWN;
    }
    bool write(const char* text,std::size_t size) noexcept {
        DWORD written=0;
        return WriteFile(handle,text,static_cast<DWORD>(size),&written,nullptr) && written==size;
    }
    std::int64_t ticks() noexcept {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }
};

constinit vpl::Trace<Stderr> trace{};

struct Stage : vpl::Step {
    explicit Stage(unsigned number) noexcept : Step(vpl_mark,number) {}
};

int last_error() { return vpl::fail_code(static_cast<int>(GetLastError())); }

// --- Installed runtime ------------------------------------------------------

class ErrorMode {
public:
    ErrorMode() { SetThreadErrorMode(SEM_FAILCRITICALERRORS|SEM_NOOPENFILEERRORBOX,&previous_); }
    ~ErrorMode() { SetThreadErrorMode(previous_,nullptr); }
    ErrorMode(const ErrorMode&)=delete;
    ErrorMode& operator=(const ErrorMode&)=delete;
private:
    DWORD previous_=0;
};

class Library {
public:
    Library()=default;
    ~Library() {
        if (!handle) return;
        if (!traced) {
            FreeLibrary(handle);
        } else if (keep) {
            vpl_mark(vpl::stage::kept,keep);
        } else {
            Stage step(vpl::stage::unload);
            const bool freed=FreeLibrary(handle)!=FALSE;
            step.done(freed ? 0 : last_error());
            if (!freed) state.unload_failed=true;
        }
    }
    Library(const Library&)=delete;
    Library& operator=(const Library&)=delete;

    template <class T> bool find(T& function,const char* name) const {
        function=reinterpret_cast<T>(GetProcAddress(handle,name));
        return function!=nullptr;
    }
    HMODULE handle=nullptr;
    bool traced=false; // The Intel runtime, not a Windows library.
    int keep=0;        // Status of a failed close. Its threads may still run.
};

struct File {
    HANDLE handle=INVALID_HANDLE_VALUE;
    File()=default;
    ~File() { if (handle!=INVALID_HANDLE_VALUE) CloseHandle(handle); }
    File(const File&)=delete;
    File& operator=(const File&)=delete;
};

bool same_path(const wchar_t* a,const wchar_t* b)
{
    return CompareStringOrdinal(a,-1,b,-1,TRUE)==CSTR_EQUAL;
}

bool append(wchar_t (&path)[kPath],std::wstring_view text)
{
    const auto used=std::wcslen(path);
    if (text.size()>=kPath-used) return false;
    std::wmemcpy(path+used,text.data(),text.size());
    path[used+text.size()]=0;
    return true;
}

// Reads the driver package folder from the software key of the present display
// device with this PCI identity. Null on success.
const char* find_package(std::uint32_t device,wchar_t (&folder)[kPath])
{
    wchar_t root[kPath]{};
    const auto length=GetSystemDirectoryW(root,static_cast<UINT>(kPath));
    if (!length || length>=kPath || !append(root,L"\\DriverStore\\FileRepository"))
        return "vpl_system_folder_unknown";

    // Not linked, so that no other mode loads it.
    Library manager;
    manager.handle=LoadLibraryExW(L"cfgmgr32.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&CM_Get_Device_ID_List_SizeW) list_size=nullptr;
    decltype(&CM_Get_Device_ID_ListW) list=nullptr;
    decltype(&CM_Locate_DevNodeW) locate=nullptr;
    decltype(&CM_Open_DevNode_Key) open=nullptr;
    if (!manager.handle || !manager.find(list_size,"CM_Get_Device_ID_List_SizeW") ||
        !manager.find(list,"CM_Get_Device_ID_ListW") || !manager.find(locate,"CM_Locate_DevNodeW") ||
        !manager.find(open,"CM_Open_DevNode_Key"))
        return "vpl_device_list_unavailable";

    constexpr wchar_t display[]=L"{4d36e968-e325-11ce-bfc1-08002be10318}";
    constexpr ULONG filter=CM_GETIDLIST_FILTER_CLASS|CM_GETIDLIST_FILTER_PRESENT;
    std::unique_ptr<wchar_t[]> ids;
    ULONG size=0;
    CONFIGRET result=CR_BUFFER_SMALL;
    for (int attempt=0;attempt<4 && result==CR_BUFFER_SMALL;++attempt) {
        if (list_size(&size,display,filter)!=CR_SUCCESS || !size || size>65536)
            return "vpl_device_list_unavailable";
        ids.reset(new (std::nothrow) wchar_t[std::size_t{size}+2]{}); // Always terminated.
        if (!ids) return "vpl_out_of_memory";
        result=list(display,ids.get(),size,filter);
    }
    if (result!=CR_SUCCESS) return "vpl_device_list_unavailable";

    unsigned devices=0, packages=0;
    const char* failure=nullptr;
    for (wchar_t* id=ids.get();*id && !failure;id+=std::wcslen(id)+1) {
        if (!vpl::is_intel_instance(id,device)) continue;
        ++devices;
        DEVINST node=0;
        HKEY key=nullptr;
        if (locate(&node,id,CM_LOCATE_DEVNODE_NORMAL)!=CR_SUCCESS ||
            open(node,KEY_QUERY_VALUE,0,RegDisposition_OpenExisting,&key,CM_REGISTRY_SOFTWARE)!=CR_SUCCESS)
            continue;
        wchar_t value[kPath]{};
        DWORD bytes=sizeof(value);
        // Plain strings only. The environment must not influence the path.
        const auto error=RegGetValueW(key,nullptr,L"DriverStorePathForVPL",RRF_RT_REG_SZ|RRF_NOEXPAND,
                                      nullptr,value,&bytes);
        RegCloseKey(key);
        if (error!=ERROR_SUCCESS) continue;
        ++packages;
        if (!vpl::is_package_folder(root,value)) failure="vpl_runtime_path_rejected";
        else {
            if (const auto end=std::wcslen(value);value[end-1]==L'\\') value[end-1]=0;
            // Equal devices share one driver. Otherwise the choice is a guess.
            if (packages>1 && !same_path(folder,value)) failure="vpl_runtime_ambiguous";
            else std::wmemcpy(folder,value,kPath);
        }
    }
    note("matching_devices",devices);
    note("runtime_folders",packages);
    if (failure) return failure;
    if (!devices) return "vpl_device_not_found";
    return packages ? nullptr : "vpl_runtime_not_installed";
}

// Null on success. The file stays open without write or delete sharing from the
// check until the library is loaded.
const char* load_runtime(std::uint32_t device,Library& library)
{
    wchar_t path[kPath]{};
    Stage folder(vpl::stage::folder);
    const auto failure=find_package(device,path);
    folder.done(failure ? -1 : 0);
    if (failure) return failure;
    if (!append(path,kLibrary) || std::wcslen(path)>=MAX_PATH) return "vpl_runtime_path_rejected";

    Stage check(vpl::stage::file);
    File file;
    file.handle=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (file.handle==INVALID_HANDLE_VALUE) {
        const auto error=GetLastError();
        note("file_error",error);
        check.done(vpl::fail_code(static_cast<int>(error)));
        return error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND ?
            "vpl_runtime_not_installed" : "vpl_runtime_unreadable";
    }
    BY_HANDLE_FILE_INFORMATION about{};
    // The resolved path differs if any folder on the way is a link.
    wchar_t actual[kPath]{};
    const auto length=GetFinalPathNameByHandleW(file.handle,actual,static_cast<DWORD>(kPath),
                                                FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
    if (GetFileType(file.handle)!=FILE_TYPE_DISK || !GetFileInformationByHandle(file.handle,&about) ||
        (about.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) ||
        !length || length>=kPath || std::wcsncmp(actual,L"\\\\?\\",4) || !same_path(actual+4,path)) {
        check.done(-1);
        return "vpl_runtime_path_rejected";
    }
    check.done(0);

    // Dependencies come from the same package or System32 only.
    Stage load(vpl::stage::load);
    library.traced=true;
    library.handle=LoadLibraryExW(path,nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library.handle) {
        const auto error=GetLastError();
        note("load_error",error);
        load.done(vpl::fail_code(static_cast<int>(error)));
        return "vpl_runtime_load_failed";
    }
    load.done(0);

    Stage where(vpl::stage::module_path);
    wchar_t loaded[kPath]{};
    const auto loaded_length=GetModuleFileNameW(library.handle,loaded,static_cast<DWORD>(kPath));
    const bool expected=loaded_length && loaded_length<kPath && same_path(loaded,path);
    where.done(expected ? 0 : -1);
    return expected ? nullptr : "vpl_runtime_path_rejected";
}

// --- Runtime interface ------------------------------------------------------

using DescribeImpls=mfxHDL*(MFX_CDECL*)(mfxImplCapsDeliveryFormat,mfxU32*);
using ReleaseImpl=mfxStatus(MFX_CDECL*)(mfxHDL);

struct Api {
    DescribeImpls describe=nullptr;
    ReleaseImpl release=nullptr;
    decltype(&MFXInitialize) initialize=nullptr;
    decltype(&MFXClose) close=nullptr;
    decltype(&MFXQueryVersion) version=nullptr;
    decltype(&MFXQueryIMPL) implementation=nullptr;
    decltype(&MFXVideoCORE_SetHandle) set_handle=nullptr;
    decltype(&MFXVideoCORE_GetHandle) get_handle=nullptr;
    decltype(&MFXVideoCORE_QueryPlatform) platform=nullptr;
    decltype(&MFXVideoENCODE_Query) query=nullptr;

    bool load(const Library& from) {
        return from.find(describe,"MFXQueryImplsDescription") &&
            from.find(release,"MFXReleaseImplDescription") && from.find(initialize,"MFXInitialize") &&
            from.find(close,"MFXClose") && from.find(version,"MFXQueryVersion") &&
            from.find(implementation,"MFXQueryIMPL") &&
            from.find(set_handle,"MFXVideoCORE_SetHandle") &&
            from.find(get_handle,"MFXVideoCORE_GetHandle") &&
            from.find(platform,"MFXVideoCORE_QueryPlatform") &&
            from.find(query,"MFXVideoENCODE_Query");
    }
};

class Descriptions {
public:
    Descriptions(const Api& api,mfxImplCapsDeliveryFormat format,const vpl::stage::List& stages)
        : release_(api.release), stages_(stages) {
        Stage step(stages_.enumerate);
        items_=api.describe(format,&count_);
        step.done(items_ && count_ ? 0 : -1);
        if (!items_) count_=0;
    }
    // The runtime frees the array together with its last entry. An excessive
    // count shares one pair of marks, which keeps the trace short.
    ~Descriptions() {
        const mfxU32 single=count_<kMaxImplementations ? count_ : kMaxImplementations;
        for (mfxU32 i=0;i<single;++i) {
            const auto item=items_[i];
            if (!item) continue;
            Stage step(stages_.release);
            const int status=release_(item);
            step.done(status);
            if (status) state.release_failed=true;
        }
        if (count_==single) return;
        Stage step(stages_.rest);
        int first=0; // The first failure.
        for (mfxU32 i=single;i<count_;++i) {
            const auto item=items_[i];
            if (!item) continue;
            const int status=release_(item);
            if (!first) first=status;
        }
        step.done(first);
        if (first) state.release_failed=true;
    }
    Descriptions(const Descriptions&)=delete;
    Descriptions& operator=(const Descriptions&)=delete;
    mfxU32 count() const { return count_; }
    template <class T> const T* get(mfxU32 i) const { return static_cast<const T*>(items_[i]); }

private:
    ReleaseImpl release_;
    vpl::stage::List stages_;
    mfxHDL* items_=nullptr;
    mfxU32 count_=0;
};

bool offers_d3d11(const mfxImplDescription& about)
{
    if (about.AccelerationMode==MFX_ACCEL_MODE_VIA_D3D11) return true;
    if (about.Version.Major!=1 || about.Version.Minor<1) return false; // No list yet.
    const auto& modes=about.AccelerationModeDescription;
    for (mfxU16 i=0;modes.Mode && i<modes.NumAccelerationModes && i<16;++i)
        if (modes.Mode[i]==MFX_ACCEL_MODE_VIA_D3D11) return true;
    return false;
}

// Finds the implementation on the very adapter of the device. The two lists are
// parallel, which the device number in each entry has to confirm.
const char* match_implementation(const Descriptions& general,const Descriptions& extended,
                                 const DXGI_ADAPTER_DESC1& adapter,mfxU32& id)
{
    const auto count=general.count();
    note("implementations",count);
    note("identities",extended.count());
    if (!count) return "vpl_no_implementation";
    if (extended.count()!=count || count>kMaxImplementations) return "vpl_identity_unavailable";

    vpl::Candidate candidates[kMaxImplementations]{};
    for (mfxU32 i=0;i<count;++i) {
        const auto* about=general.get<mfxImplDescription>(i);
        const auto* identity=extended.get<mfxExtendedDeviceId>(i);
        if (!about || !identity || about->Version.Major!=1 || identity->Version.Major!=1)
            return "vpl_identity_unavailable";
        auto& c=candidates[i];
        c.intel=about->VendorID==0x8086 && identity->VendorID==0x8086;
        c.hardware=about->Impl==MFX_IMPL_TYPE_HARDWARE;
        c.d3d11=offers_d3d11(*about);
        c.device=identity->DeviceID==adapter.DeviceId &&
            vpl::is_device_text(about->Dev.DeviceID,std::size(about->Dev.DeviceID),adapter.DeviceId);
        c.luid=identity->LUIDValid==1 &&
            !std::memcmp(identity->DeviceLUID,&adapter.AdapterLuid,sizeof(LUID));
    }
    const int chosen=vpl::choose(candidates,count);
    note("implementation",chosen);
    if (chosen==vpl::ambiguous) return "vpl_adapter_ambiguous";
    if (chosen<0) return "vpl_adapter_not_matched";
    id=general.get<mfxImplDescription>(static_cast<mfxU32>(chosen))->VendorImplID;
    return nullptr;
}

const char* choose_implementation(const Api& api,const DXGI_ADAPTER_DESC1& adapter,mfxU32& id)
{
    const Descriptions general(api,MFX_IMPLCAPS_IMPLDESCSTRUCTURE,vpl::stage::general);
    const Descriptions extended(api,MFX_IMPLCAPS_DEVICE_ID_EXTENDED,vpl::stage::extended);
    Stage step(vpl::stage::read);
    const auto failure=match_implementation(general,extended,adapter,id);
    step.done(failure ? -1 : 0);
    return failure; // Releases the extended list first, then the general one.
}

// --- Request ----------------------------------------------------------------

struct Format { mfxU32 fourcc; mfxU16 profile, chroma, depth, shift; };

constexpr Format kY210{MFX_FOURCC_Y210,MFX_PROFILE_HEVC_REXT,MFX_CHROMAFORMAT_YUV422,10,1};
constexpr Format kP010{MFX_FOURCC_P010,MFX_PROFILE_HEVC_MAIN10,MFX_CHROMAFORMAT_YUV420,10,1};
constexpr Format kNv12{MFX_FOURCC_NV12,MFX_PROFILE_HEVC_MAIN,MFX_CHROMAFORMAT_YUV420,8,0};

// A parameter set with its own extension buffers. It points into itself.
struct Parameters {
    mfxVideoParam video{};
    mfxExtCodingOption3 output{};
    mfxExtVideoSignalInfo color{};
    mfxExtBuffer* list[2]{&output.Header,&color.Header};

    // Leaves all but the mandatory codec and buffer headers at zero.
    explicit Parameters(bool with_color) {
        output.Header={MFX_EXTBUFF_CODING_OPTION3,sizeof(output)};
        color.Header={MFX_EXTBUFF_VIDEO_SIGNAL_INFO,sizeof(color)};
        video.mfx.CodecId=MFX_CODEC_HEVC;
        video.ExtParam=list;
        video.NumExtParam=static_cast<mfxU16>(with_color ? 2 : 1);
    }
    Parameters(const Parameters&)=delete;
    Parameters& operator=(const Parameters&)=delete;

    void request(const Format& f) {
        auto& m=video.mfx;
        m.CodecProfile=f.profile; // The runtime chooses level, tier and buffers.
        m.BRCParamMultiplier=kMultiplier;
        m.RateControlMethod=MFX_RATECONTROL_CBR;
        m.TargetKbps=m.MaxKbps=kKbps;
        m.GopPicSize=kGop;
        m.GopRefDist=1;  // No B frames.
        m.IdrInterval=1; // Every I frame is an IDR frame in HEVC.
        auto& i=m.FrameInfo;
        i.FourCC=f.fourcc;
        i.ChromaFormat=f.chroma;
        i.BitDepthLuma=i.BitDepthChroma=f.depth;
        i.Shift=f.shift;
        i.Width=i.CropW=kWidth;
        i.Height=i.CropH=kHeight;
        i.FrameRateExtN=kRate;
        i.FrameRateExtD=1;
        i.PicStruct=MFX_PICSTRUCT_PROGRESSIVE;
        video.AsyncDepth=1;
        video.IOPattern=MFX_IOPATTERN_IN_VIDEO_MEMORY;
        // Without this the runtime could derive another output than the input.
        output.TargetChromaFormatPlus1=static_cast<mfxU16>(f.chroma+1);
        output.TargetBitDepthLuma=output.TargetBitDepthChroma=f.depth;
        color.VideoFormat=5; // Unspecified, the HEVC default.
        color.VideoFullRange=0;
        color.ColourDescriptionPresent=1;
        color.ColourPrimaries=9;           // BT.2020
        color.TransferCharacteristics=16;  // PQ
        color.MatrixCoefficients=9;        // BT.2020 non-constant luminance
    }
    bool intact(bool with_color) const {
        return video.ExtParam==list && video.NumExtParam==(with_color ? 2 : 1) &&
            list[0]==&output.Header && list[1]==&color.Header &&
            output.Header.BufferId==MFX_EXTBUFF_CODING_OPTION3 && output.Header.BufferSz==sizeof(output) &&
            color.Header.BufferId==MFX_EXTBUFF_VIDEO_SIGNAL_INFO && color.Header.BufferSz==sizeof(color);
    }
};

void record(Pass& pass,const Parameters& in,const Parameters& out,bool with_color)
{
    const auto &a=in.video.mfx, &b=out.video.mfx;
    const auto &x=a.FrameInfo, &y=b.FrameInfo;
    constexpr auto format=Need::format, color=Need::color, observe=Need::observe;
    pass.add("codec",a.CodecId,b.CodecId,format);
    pass.add("profile",a.CodecProfile,b.CodecProfile,format);
    pass.add("input_fourcc",x.FourCC,y.FourCC,format);
    pass.add("input_chroma",x.ChromaFormat,y.ChromaFormat,format);
    pass.add("input_depth_luma",x.BitDepthLuma,y.BitDepthLuma,format);
    pass.add("input_depth_chroma",x.BitDepthChroma,y.BitDepthChroma,format);
    pass.add("input_shift",x.Shift,y.Shift,format);
    pass.add("output_chroma_plus1",in.output.TargetChromaFormatPlus1,out.output.TargetChromaFormatPlus1,format);
    pass.add("output_depth_luma",in.output.TargetBitDepthLuma,out.output.TargetBitDepthLuma,format);
    pass.add("output_depth_chroma",in.output.TargetBitDepthChroma,out.output.TargetBitDepthChroma,format);
    pass.add("width",x.Width,y.Width,format);
    pass.add("height",x.Height,y.Height,format);
    pass.add("crop_x",x.CropX,y.CropX,format);
    pass.add("crop_y",x.CropY,y.CropY,format);
    pass.add("crop_width",x.CropW,y.CropW,format);
    pass.add("crop_height",x.CropH,y.CropH,format);
    pass.add("rate_numerator",x.FrameRateExtN,y.FrameRateExtN,format);
    pass.add("rate_denominator",x.FrameRateExtD,y.FrameRateExtD,format);
    pass.add("picture_structure",x.PicStruct,y.PicStruct,format);
    pass.add("rate_control",a.RateControlMethod,b.RateControlMethod,format);
    pass.add("target_kbps",vpl::kbps(a.TargetKbps,a.BRCParamMultiplier),
             vpl::kbps(b.TargetKbps,b.BRCParamMultiplier),format);
    pass.add("max_kbps",vpl::kbps(a.MaxKbps,a.BRCParamMultiplier),
             vpl::kbps(b.MaxKbps,b.BRCParamMultiplier),format);
    pass.add("gop",a.GopPicSize,b.GopPicSize,format);
    pass.add("reference_distance",a.GopRefDist,b.GopRefDist,format);
    pass.add("idr_interval",a.IdrInterval,b.IdrInterval,format);
    pass.add("async_depth",in.video.AsyncDepth,out.video.AsyncDepth,format);
    pass.add("io_pattern",in.video.IOPattern,out.video.IOPattern,format);
    pass.add("level_tier",a.CodecLevel,b.CodecLevel,observe);
    pass.add("low_power",a.LowPower,b.LowPower,observe);
    pass.add("target_usage",a.TargetUsage,b.TargetUsage,observe);
    pass.add("reference_frames",a.NumRefFrame,b.NumRefFrame,observe);
    pass.add("buffer_kilobytes",vpl::kbps(a.BufferSizeInKB,a.BRCParamMultiplier),
             vpl::kbps(b.BufferSizeInKB,b.BRCParamMultiplier),observe);
    if (!with_color) return;
    const auto &c=in.color, &d=out.color;
    pass.add("video_format",c.VideoFormat,d.VideoFormat,color);
    pass.add("full_range",c.VideoFullRange,d.VideoFullRange,color);
    pass.add("color_described",c.ColourDescriptionPresent,d.ColourDescriptionPresent,color);
    pass.add("primaries",c.ColourPrimaries,d.ColourPrimaries,color);
    pass.add("transfer",c.TransferCharacteristics,d.TransferCharacteristics,color);
    pass.add("matrix",c.MatrixCoefficients,d.MatrixCoefficients,color);
}

const char* ask(const Api& api,mfxSession session,const Format& format,bool with_color,Pass& pass)
{
    // The runtime gets a copy, so it cannot alter what the answer is compared to.
    Parameters wanted(with_color), in(with_color), out(with_color);
    wanted.request(format);
    in.request(format);
    Stage step(with_color ? vpl::stage::query_color : vpl::stage::query_plain);
    const auto status=api.query(session,&in.video,&out.video);
    step.done(status);
    pass.ran=true;
    pass.status=status;
    if (!out.intact(with_color)) return "vpl_query_malformed";
    record(pass,wanted,out,with_color);
    return vpl::verdict(status,pass.changes());
}

// Runs one call between its marks.
template <class Call> mfxStatus traced(unsigned stage,Call call)
{
    Stage step(stage);
    const mfxStatus status=call();
    step.done(status);
    return status;
}

struct BoundDevice {
    ComPtr<ID3D11Device> device;
    BoundDevice()=default;
    ~BoundDevice() {
        if (!device) return;
        Stage step(vpl::stage::release_device);
        device.Reset();
        step.done(0); // Release has no status.
    }
    BoundDevice(const BoundDevice&)=delete;
    BoundDevice& operator=(const BoundDevice&)=delete;
};

const char* query_session(const Api& api,mfxSession session,ID3D11Device* device,
                          const DXGI_ADAPTER_DESC1& adapter,const Format& format)
{
    mfxVersion version{};
    auto status=traced(vpl::stage::version,[&] { return api.version(session,&version); });
    note("version_status",status);
    note("api_major",version.Major);
    note("api_minor",version.Minor);
    if (status!=MFX_ERR_NONE || version.Major!=2) return "vpl_version_unsupported";

    status=traced(vpl::stage::set_handle,
                  [&] { return api.set_handle(session,MFX_HANDLE_D3D11_DEVICE,device); });
    note("bind_status",status);
    if (status!=MFX_ERR_NONE) return "vpl_device_not_bound";

    // Per mfxvideo.h the handle comes with a reference that the caller releases.
    mfxHDL handle=nullptr;
    BoundDevice bound;
    {
        Stage step(vpl::stage::get_handle);
        status=api.get_handle(session,MFX_HANDLE_D3D11_DEVICE,&handle);
        if (status==MFX_ERR_NONE && handle) bound.device.Attach(static_cast<ID3D11Device*>(handle));
        step.done(status==MFX_ERR_NONE && bound.device.Get()!=device ? -1 : status);
    }
    const bool same=bound.device.Get()==device;
    note("get_handle_status",status);
    note("bound_same_device",same);
    if (!same) return "vpl_device_not_bound";

    mfxIMPL implementation=0;
    status=traced(vpl::stage::implementation,[&] { return api.implementation(session,&implementation); });
    note("implementation_status",status);
    note("session_implementation",implementation);
    if (status!=MFX_ERR_NONE || !vpl::is_hardware_d3d11(implementation)) return "vpl_not_hardware_d3d11";

    mfxPlatform platform{};
    platform.MediaAdapterType=MFX_MEDIA_UNKNOWN; // Zero would read as integrated.
    status=traced(vpl::stage::platform,[&] { return api.platform(session,&platform); });
    note("platform_status",status);
    note("platform_device",platform.DeviceId);
    note("platform_adapter_type",platform.MediaAdapterType);
    if (status!=MFX_ERR_NONE || platform.DeviceId!=adapter.DeviceId) return "vpl_platform_mismatch";
    // In addition to the DXCore check that precedes the 8-bit modes.
    if (!vpl::allows_depth(format.depth,platform.MediaAdapterType)) return "vpl_adapter_not_integrated";

    const auto result=ask(api,session,format,true,state.passes[0]);
    // Shows whether color is the obstacle. Never changes the result.
    if (result!=vpl::supported && !vpl::is_device_failure(state.passes[0].status))
        ask(api,session,format,false,state.passes[1]);
    return result;
}

const char* query_adapter(ID3D11Device* device,const Format& format)
{
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Multithread> threads;
    ComPtr<ID3D11VideoDevice> video;
    Stage inspect(vpl::stage::adapter);
    HRESULT hr=S_OK; // The failed call, if it was one.
    device->GetImmediateContext(context.GetAddressOf());
    if (!(device->GetCreationFlags()&D3D11_CREATE_DEVICE_VIDEO_SUPPORT) ||
        FAILED(hr=device->QueryInterface(IID_PPV_ARGS(video.GetAddressOf()))) ||
        FAILED(hr=context.As(&threads)) || !threads->GetMultithreadProtected()) {
        inspect.done(vpl::fail_code(hr));
        return "vpl_device_not_prepared";
    }

    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> parent;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 about{};
    if (FAILED(hr=device->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf()))) ||
        FAILED(hr=dxgi->GetAdapter(parent.GetAddressOf())) || FAILED(hr=parent.As(&adapter)) ||
        FAILED(hr=adapter->GetDesc1(&about))) {
        inspect.done(vpl::fail_code(hr));
        return "vpl_adapter_unknown";
    }
    inspect.done(0);
    note("adapter_vendor",about.VendorId);
    note("adapter_device",about.DeviceId);
    if (about.VendorId!=0x8086 || (about.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)) return "vpl_adapter_not_intel";

    const ErrorMode quiet;
    Library library;
    if (const auto failure=load_runtime(about.DeviceId,library)) return failure;
    Api api;
    {
        Stage step(vpl::stage::functions);
        const bool complete=api.load(library);
        step.done(complete ? 0 : last_error());
        if (!complete) return "vpl_runtime_incomplete";
    }

    mfxInitializationParam start{};
    start.AccelerationMode=MFX_ACCEL_MODE_VIA_D3D11;
    if (const auto failure=choose_implementation(api,about,start.VendorImplID)) return failure;
    if (state.release_failed) return "vpl_description_release_failed";
    mfxSession session=nullptr;
    Stage open(vpl::stage::initialize);
    const auto opened=api.initialize(start,&session);
    open.done(opened==MFX_ERR_NONE && !session ? -1 : opened);
    note("session_status",opened);
    const char* result="vpl_session_failed";
    if (opened==MFX_ERR_NONE && session) result=query_session(api,session,device,about,format);
    if (session) {
        const auto closed=traced(vpl::stage::close,[&] { return api.close(session); });
        note("close_status",closed);
        if (closed!=MFX_ERR_NONE) {
            library.keep=closed;
            if (result==vpl::supported) result="vpl_close_failed";
        }
    }
    Stage health(vpl::stage::removed);
    const auto removed=device->GetDeviceRemovedReason();
    health.done(removed);
    note("device_removed_reason",removed);
    return FAILED(removed) ? "vpl_device_removed" : result;
}

} // namespace

void vpl_mark(unsigned stage,int status) noexcept
{
    const auto error=GetLastError(); // Callers read it after the mark.
    trace.mark(stage,status);
    SetLastError(error);
}

bool vpl_trace_valid() noexcept
{
    const auto error=GetLastError();
    const bool valid=trace.valid();
    SetLastError(error);
    return valid;
}

const char* query_vpl(ID3D11Device* device,unsigned depth,bool is422)
{
    Stage step(vpl::stage::query);
    state.count=0;
    state.release_failed=state.unload_failed=false;
    for (auto& pass : state.passes) { pass.ran=false; pass.status=0; pass.count=0; }
    const bool valid=device && (depth==8 || depth==10) && (!is422 || depth==10);
    auto result=valid ? query_adapter(device,is422 ? kY210 : depth==10 ? kP010 : kNv12) :
        "vpl_invalid_request";
    if (state.unload_failed && result==vpl::supported) result="vpl_unload_failed";
    step.done(result==vpl::supported ? 0 : -1); // The report has the reason.
    return result;
}

void write_vpl_diagnostics(std::ostream& out)
{
    out<<"# vpl_header_api\t"<<MFX_VERSION_MAJOR<<'\t'<<MFX_VERSION_MINOR<<'\n';
    for (std::size_t i=0;i<state.count;++i)
        out<<"# vpl_"<<state.values[i].name<<'\t'<<state.values[i].value<<'\n';
    for (int p=0;p<2;++p) {
        const auto& pass=state.passes[p];
        if (!pass.ran) continue;
        const auto changes=pass.changes();
        out<<"# vpl_query\t"<<p<<'\t'<<pass.status<<'\t'<<changes.format<<'\t'<<changes.color<<'\n';
        for (std::size_t i=0;i<pass.count;++i) {
            const auto& f=pass.fields[i];
            out<<"# vpl_field\t"<<p<<'\t'<<f.name<<'\t'<<static_cast<int>(f.need)<<'\t'<<f.requested<<'\t'
               <<f.returned<<'\t'<<static_cast<int>(vpl::compare(f))<<'\n';
        }
    }
}

} // namespace fr41
