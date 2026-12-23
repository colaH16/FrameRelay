// AC-039..041. Portable policy, packing, release, packet and schema checks.
#include "../windows/probe.hpp"
#include "../windows/profile.hpp"
#include <cstdlib>
#include <iostream>
#include <map>
#include <sstream>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << '\n'; std::abort(); } } while(false)

using namespace fr::perf;
static Row logged;
static void save(const Row& r) noexcept { logged=r; }

static auto columns(const Row& r) {
    std::map<std::string,std::string> fields;
    auto h=csv_header(), line=csv_row(r);
    CHECK(h.back()=='\n' && line.back()=='\n');
    h.back()=','; line.back()=',';
    std::istringstream names(h), values(line);
    std::string name,value;
    while (std::getline(names,name,',')) {
        CHECK(std::getline(values,value,','));
        CHECK(fields.emplace(name,value).second);
    }
    CHECK(!std::getline(values,value,','));
    return fields;
}
int main() {
    using fr::trial::parse;
    using fr::trial::Probe;
    CHECK(parse(L"").probe==Probe::off && parse(L"--profile").probe==Probe::off);
    CHECK(parse(L"--profile --probe-none").probe==Probe::none);
    CHECK(parse(L"--profile --probe-wgc").probe==Probe::wgc);
    CHECK(!parse(L"--self-test").invalid);
    for (auto s:{L"--PROFILE --PROBE-NONE", L"--probe-none", L"--probe-wgc", L"--profile --probe-wgc --wgc-default",
                 L"--profile --probe-none --probe-wgc",L"--profile --probe-invalid"})
        CHECK(parse(s).invalid);

    for (bool packed : {false,true}) {
        std::vector<uint8_t> data(128,0xff);
        fr::trial::grey(data,packed,34,4);
        CHECK(data.size()==fr::bytes(packed?fr::Packed:fr::Video,34,4));
        for (size_t bit=0;bit<data.size()*8;++bit) {
            const auto pos=packed?bit%10:bit%32;
            CHECK(((data[bit/8]>>(bit%8))&1)==(pos==9||pos==19||pos==29));
        }
    }
    int outstanding=0,returned=0;
    auto take=[&] { CHECK(!outstanding); return ++outstanding; };
    auto release=[&](int f) { CHECK(f==1); --outstanding; ++returned; };
    CHECK(fr::trial::drain_probe(take,release)==8 && returned==8 && !outstanding);
    CHECK(!fr::trial::drain_probe([]{return 0;},release));

    Snapshot a{1,17,21,3,9,6,5,25},b{1,29,28,4,14,8,5,36};
    CHECK(difference(a,b).rwin==5 && difference(a,b).cwnd==2);
    CHECK(difference(b,a).version<0 && difference({},{}).version<0);
    auto reset=b; reset.sender=0;
    CHECK(difference(a,reset).version<0);
    auto v0a=a,v0b=b; v0a.version=v0b.version=0;
    CHECK(difference(a,v0b).version<0);
    CHECK(difference(v0a,v0b).version==0 && difference(v0a,v0b).rwin==0);
    WritePart header{12},body{52};
    header.wrote(48,48); body.wrote(2,7); body.wrote(5,5);
    Bucket sample{};
    sample.audio_tcp.observe(header,body,v0a,v0b,3);
    sample.video_tcp.observe(header,body,a,b,8);
    sample.video_tcp.observe(header,{},a,reset,2);
    sample.config={fr::trial::Mode::interval8,fr::trial::Status::applied,2,80000};
    {
        Recorder recorder({1,34,4,60,true,false},0,save);
        recorder.record(1,0,Mode::ProbeWgc,sample,7);
        recorder.record(2,1,Mode::ProbeWgc,sample,7);
    }
    auto f=columns(logged);
    CHECK(f["mode"]=="probe_wgc" && f["wgc_min_100ns"]=="80000");
    CHECK(f["synthetic_sent"]=="2" && !logged.fresh && !logged.repeats && logged.video_bytes==14);
    CHECK(f["tcp_audio_v0"]=="2" && f["tcp_audio_rwin_ms"].empty());
    CHECK(f["tcp_video_packets"]=="4" && f["tcp_video_unknown"]=="2");
    CHECK(f["tcp_video_rwin_ms"]=="10" && f["tcp_video_worst_rwin_ms"]=="5");
    CHECK(f["tcp_video_worst_ns"]=="64" && f["tcp_video_body_partial"]=="2");
    CHECK(f["tcp_video_retrans_bytes"]=="14" && f["tcp_video_query_ns"]=="20");
    Row r{}; r.mode=Mode::ProbeNone;
    const auto none=columns(r);
    CHECK(none.at("wgc_status").empty() && none.at("tcp_video_worst_version").empty());
    CHECK(none.at("mode")=="probe_none" && none.at("tcp_video_rtt_max_us").empty());
}
