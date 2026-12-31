#include <windows.h>
#include <d3dcompiler.h>
#include <psapi.h>
#include <wrl/client.h>
#include "compression_stats.hpp"
#include "compression_run.hpp"
#include "pack_shader.hpp"
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>

namespace fr41 {
// Keep the readback copy observable across translation units in Release.
__declspec(noinline) void consume_raw(const void* data) {
    static const void* volatile sink;
    sink=data;
}
namespace {
Budget limit{};
bool emitted=false;
bool accepted=false;
bool write_result(const std::string& text) {
    DWORD n=0;
    return text.size()<=4*1024*1024 &&
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),text.data(),static_cast<DWORD>(text.size()),&n,nullptr)
        && n==text.size();
}
}

// AC-156/160. One numeric report after the timed section, no paths, names,
// frame contents, hardware serial numbers, or free-form driver messages.
bool report(const Options& o,const char* status,const std::vector<Row>& rows,
            double cpu,unsigned vendor,unsigned deviceId) {
    if(emitted) return false;
    const Stats s=summarize(o,rows,limit);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out<<std::fixed<<std::setprecision(3);
    const std::string_view reason=status?status:"unknown";
    const bool validReason=!reason.empty() && reason.size()<=80 &&
        reason.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789.-")==reason.npos;
    out<<"# fr41\t1\n# status\t"<<(validReason?reason:"unknown")<<"\n# mode\t"<<modes[static_cast<unsigned>(o.mode)]
       <<"\n# hdr\t"<<o.hdr<<"\n# adapter\t"<<o.adapter<<"\n# vendor_device\t"<<vendor<<'\t'<<deviceId
       <<"\n# seconds\t"<<o.seconds<<"\n# frames\t"<<rows.size()<<"\n# rows_valid\t"<<s.valid
       <<"\n# full_count_within_deadline\t"<<s.complete<<"\n# cpu_seconds\t"<<cpu<<"\n# last_done_us\t"<<s.end_us;
    PROCESS_MEMORY_COUNTERS pm{};
    if(GetProcessMemoryInfo(GetCurrentProcess(),&pm,sizeof(pm)))
        out<<"\n# process_peak_working_set_bytes\t"<<pm.PeakWorkingSetSize;
    out<<"\n# bytes_total_peak1s_peak10s_maxkey\t"<<s.total<<'\t'<<s.peak1<<'\t'<<s.peak10<<'\t'<<s.maxKey
       <<"\n# due_to_done_us_p50_p95_p99_max\t"<<s.p50<<'\t'<<s.p95<<'\t'<<s.p99<<'\t'<<s.maxLatency;
    for(unsigned i=0;i<s.scene.size();++i) {
        const auto& x=s.scene[i];
        out<<"\n# scene_frames_bytes\t"<<i<<'\t'<<x.frames<<'\t'<<x.bytes;
    }
    if(s.total && s.complete && o.mode!=Mode::Verify) {
        out<<"\n# payload_mbps\t"<<(8.*double(s.total)/o.seconds/1e6)
           <<"\n# v210_ratio\t"<<(double(fr::bytes(fr::Video,1920,1200))*double(rows.size())/double(s.total));
        if(limit.goodput_mbps)
            out<<"\n# input_goodput_reserve_mbps\t"<<limit.goodput_mbps<<'\t'<<limit.reserve_mbps
               <<"\n# modeled_video_mbps\t"<<limit.bytes_per_us()*8
               <<"\n# modeled_peak_tail_bytes_max_finish_us\t"<<s.maxQueue<<'\t'<<s.tailQueue<<'\t'<<s.worstFinishUs
               <<"\n# modeled_over_budget\t"<<(s.worstFinishUs>500000. || double(s.total)>limit.bytes_per_us()*1e6*o.seconds);
    }
    out<<"\nindex\tscene\tbytes\tkey\tdue_us\tbegin_us\tdone_us\n";
    if(s.valid) for(const auto& r:rows)
        out<<r.index<<'\t'<<r.scene<<'\t'<<r.bytes<<'\t'<<r.key<<'\t'<<r.due_us<<'\t'<<r.begin_us<<'\t'<<r.done_us<<'\n';
    emitted=true;
    const bool written=out.good() && write_result(out.str());
    accepted=written && s.complete && validReason && reason=="ok";
    return written;
}
} // namespace fr41

int compression_main(const wchar_t* args) noexcept {
    using namespace fr41;
    try {
        if(std::wstring_view(args)==L"--compression-test self-test") {
            const std::string pack=std::string(fr::capture::kShader)+planar_shader;
            for(auto hdr:{"0","1"}) {
                D3D_SHADER_MACRO defs[]={{"HDR",hdr},{"DRAW_POINTER","0"},{nullptr,nullptr}};
                auto compile=[&](std::string_view src,const char* entry) {
                    Microsoft::WRL::ComPtr<ID3DBlob> blob,errors;
                    const auto hr=D3DCompile(src.data(),src.size(),nullptr,defs,nullptr,entry,
                                             "cs_5_0",D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&blob,&errors);
                    if(FAILED(hr) && errors)
                        write_result(std::string(static_cast<const char*>(errors->GetBufferPointer()),errors->GetBufferSize()));
                    return SUCCEEDED(hr);
                };
                if(!compile(generator_shader,"main") || !compile(pack,"mainY210") ||
                   !compile(pack,"mainP010") || !compile(pack,"mainP010Chroma")) return 4;
            }
            return 0;
        }
        Options o{};
        if(!parse_test(args,o,limit)) return 2;
        HANDLE h=GetStdHandle(STD_OUTPUT_HANDLE);
        if(!h || h==INVALID_HANDLE_VALUE || GetFileType(h)==FILE_TYPE_UNKNOWN) return 3;
        if(o.mode==Mode::Hevc422 || o.mode==Mode::Hevc420) {
            // Delay imports keep the sender functional on Windows N without MF.
            if(!LoadLibraryExW(L"mfplat.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32) ||
               !LoadLibraryExW(L"mf.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                report(o,"media_foundation_unavailable",{},0,0,0);
                return 5;
            }
        }
        const int result=run(o);
        return result?result:(emitted && accepted ? 0:6);
    } catch (...) { return 7; }
}
