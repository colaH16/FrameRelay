#include "../common/control.hpp"
#include "../common/media_stats.hpp"
#include "../common/handshake.hpp"
#include "../common/packed.hpp"
#include <iostream>
#include <string>
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; return 1; } } while(false)
int main() {
    // AC-123. Both UIs and the command line must reject malformed input.
    static_assert(fr::port == 42110 && fr::legacy_port == 52110);
    static_assert(fr::parse_port("42110") == fr::port && fr::parse_port(L"52110") == fr::legacy_port);
    for (uint32_t i = 0; i <= 65536; ++i) {
        const auto expected = ((i >= 1024 && i <= 49151) || i == 52110) ? i : 0u;
        CHECK(fr::parse_port(std::to_string(i)) == expected);
        CHECK(fr::parse_port(std::to_wstring(i)) == expected);
    }
    for (const auto *bad : {"", "01024", "+1234", "-1234", "1024 ", " 1024", "1024x", "1024.0",
                            "4e03", "0x400", "9999999999999999999"})
        CHECK(!fr::parse_port(bad));
    CHECK(!fr::parse_port(std::wstring_view(L"1024\0", 5)));
    // AC-012 media rates and sequence gaps
    fr::MediaStats s;
    CHECK(!s.ready);
    CHECK(!s.publish(0));                       // invalid window
    s.add(true, 100, 125000);                   // first video: no misses
    s.add(true, 101, 125000);
    s.add(true, 104, 125000);                   // gap: 102, 103 missed
    s.add(true, 104, 125000);                   // repeat ignored
    s.add(true, 102, 125000);                   // out of order ignored
    s.add(false, 9000, 125000);                 // audio: bytes only, no gap check
    CHECK(s.skipped == 2);
    CHECK(s.publish(1'000'000'000));
    CHECK(s.ready);
    CHECK(s.fps == 5.0);
    CHECK(s.mbps == 6.0);                       // 750000 B * 8 / 1 s / 1e6
    CHECK(s.publish(500'000'000));              // idle window still publishes
    CHECK(s.fps == 0.0);
    CHECK(s.mbps == 0.0);
    CHECK(s.skipped == 2);                      // cumulative, kept across windows
    s.reset();
    CHECK(!s.ready);
    CHECK(s.skipped == 0);
    s.add(true, 7, 10);                         // first video after reset: no misses
    CHECK(s.skipped == 0);
    // AC-013. Only exact greetings and padded identities are supported.
    CHECK(fr::protocol("FrameRelay/3\n")==3 && fr::protocol("FrameRelay/4\n")==4);
    // AC-014–017. Never accept a control record as legacy media.
    CHECK(fr::protocol(fr::hello5)==5 && !fr::valid(fr::control_header()));
    auto control=fr::control_header();
    CHECK(fr::valid_control(control));
    ++control.size;
    CHECK(!fr::valid_control(control));
    CHECK(fr::valid_request({'R',1,0,0,0}) && !fr::valid_request({'R',1,1,0,0}));
    CHECK(fr::valid_request({'A',2,1,100000,240}) && fr::valid_request({'A',3,1,1,1}));
    CHECK(!fr::valid_request({'A',4,1,100001,60}) && !fr::valid_request({'A',4,1,8000,241}));
    CHECK(!fr::valid_request({'A',5,0,1,1}) && !fr::valid_request({'A',0,1,1,1}));
    fr::Report report{fr::Snapshot,0,1,8000,60,3440,1440,{},{}};
    CHECK(fr::valid_report(report));
    report.result=fr::Saved;
    CHECK(!fr::valid_report(report));
    report.id=1;
    report.display[511]='x';
    CHECK(!fr::valid_report(report));
    CHECK(!fr::protocol("FrameRelay/9\n") && !fr::protocol("FrameRelay/4\r\n"));
    // AC-024–026. Version 5 does not carry or overwrite capture preferences.
    CHECK(fr::protocol(fr::hello6)==6);
    CHECK(!fr::valid_control(fr::control_header(6),5));
    CHECK(!fr::valid_control(fr::control_header(5),6));
    CHECK(fr::valid_control(fr::control_header(6),6));
    fr::Request change{'A',1,1,8000,60};
    CHECK(!fr::valid_request(change,6));
    CHECK(fr::requested_capture(change,true) && !fr::requested_capture(change,false));
    change.capture=1;
    CHECK(fr::valid_request(change,6) && !fr::valid_request(change,5));
    CHECK(!fr::requested_capture(change,true));
    change.capture=2;
    CHECK(fr::valid_request(change,6) && fr::requested_capture(change,false));
    change.capture=3;
    CHECK(!fr::valid_request(change,6) && !fr::valid_request({'R',1,0,0,0,1},6));
    report={fr::Snapshot,0,1,8000,60,3440,1440,{},{},2,fr::DesktopFrames};
    CHECK(fr::valid_report(report,6) && !fr::valid_report(report,5));
    report.active=fr::AppFrames;
    CHECK(fr::valid_report(report,6));
    report.capture=1;
    CHECK(!fr::valid_report(report,6));
    report.active=fr::Retrying;
    CHECK(!fr::valid_report(report,6));
    report.capture=2;
    CHECK(fr::valid_report(report,6));
    report.active=4;
    CHECK(!fr::valid_report(report,6));
    // AC-130. The greeting is the only way to opt into the wider records.
    CHECK(fr::protocol(fr::hello7)==7);
    for (int sender : {5,6,7,8})
        for (int receiver : {5,6,7,8})
            CHECK(fr::valid_control(fr::control_header(sender),receiver)==(sender==receiver));
    CHECK(fr::request_size(9)==0 && fr::report_size(9)==0);
    CHECK(fr::protocol(fr::hello8)==8);
    for (char op : {'U','V'}) {
        fr::Request req{uint32_t(op),1,1,0,0};
        CHECK(fr::valid_request(req,8));
        for (int old : {3,4,5,6,7,9}) CHECK(!fr::valid_request(req,old));
        for (auto member : {&fr::Request::mbps,&fr::Request::fps,&fr::Request::capture,
                            &fr::Request::cursors,&fr::Request::id,&fr::Request::revision}) {
            auto invalid=req;
            invalid.*member ^= 1u;
            CHECK(!fr::valid_request(invalid,8));
        }
    }
    for (uint32_t code : {3u,4u,5u,6u,7u}) {
        fr::Report state{code,1,1,8000,60,3440,1440,{},{},2,fr::DesktopFrames};
        CHECK(!fr::valid_report(state,7));
        state.audio_epoch=2;
        for (uint32_t i=0; i<=5; ++i) {
            state.audio_state=i;
            CHECK(fr::valid_report(state,8)==(code<=6 && i<=4));
        }
        state.audio_state=1;
        state.id=0;
        CHECK(!fr::valid_report(state,8));
        state.result=fr::Snapshot;
        CHECK(fr::valid_report(state,8) && !fr::valid_report(state,7));
    }
    CHECK(fr::valid_request({'R',1,0,0,0},7));
    CHECK(!fr::valid_request({'R',1,0,0,0,0,1},7));
    change.capture=2;
    report.active=fr::AppFrames;
    for (uint32_t mask : {0u,1u,2u,3u,4u,0x80000000u,0xffffffffu}) {
        change.cursors=report.cursors=mask;
        CHECK(fr::valid_request(change,7)==(mask<=3));
        CHECK(fr::valid_request(change,6)==(mask==0));
        for (uint32_t status=0; status<=4; ++status) {
            report.cursor_status=status;
            CHECK(fr::valid_report(report,7)==(mask<=3 && status<=3));
            CHECK(fr::valid_report(report,6)==(!mask && !status));
        }
    }
    std::string_view version,build;
    auto msg=fr::identity("0.1.1","5");
    CHECK(fr::parse_identity(msg,version,build) && version=="0.1.1" && build=="5");
    msg[47]=1;
    CHECK(!fr::parse_identity(msg,version,build));
    msg=fr::identity("1.20.3","local");
    CHECK(fr::parse_identity(msg,version,build));
    msg[0]='?';
    CHECK(!fr::parse_identity(msg,version,build));
    for(auto vstr : {"","a.b.c","1..3","1.2","0.1.1.1","<b>","123456789123456789.1.2"}) {
        msg=fr::identity(vstr,"5"); CHECK(!fr::parse_identity(msg,version,build));
    }
    for(auto bstr : {"0","","<tag>","12345678912345678912"}) {
        msg=fr::identity("1.2.3",bstr); CHECK(!fr::parse_identity(msg,version,build));
    }
    // AC-002 Reject wildcard, broadcast and public endpoints.
    CHECK(fr::private_ip(0x0a000001) && fr::private_ip(0xac1ffffe) && fr::private_ip(0xc0a80002));
    CHECK(!fr::private_ip(0) && !fr::private_ip(0xffffffff) && !fr::private_ip(0xac200001));
    // AC-003 Beam v210, tightly packed even at widths not divisible by six.
    static_assert(fr::stride(3440)==9184 && fr::stride(1920)==5120);
    fr::Header v{fr::signature,fr::Video,9184*1440,3440,1440,1,1,0,60,fr::profile(true,8)};
    CHECK(fr::valid(v));
    --v.size; CHECK(!fr::valid(v));
    v.width=0xffffffff; CHECK(!fr::valid(v));
    fr::Header a{fr::signature,fr::Audio,800*32,0,0,800,1,0,0,fr::profile(true,8)};
    CHECK(fr::valid(a));
    a.size=800*8; CHECK(!fr::valid(a));
    a.frames=0x80000001; a.size=32; CHECK(!fr::valid(a));
    CHECK(!fr::valid({fr::signature,fr::Error,1025,0,0,0,0,0}));
    CHECK(!fr::valid({0,fr::Audio,32,0,0,1,1,0}));
    // AC-004/006 Preserve native dimensions and configured rate, changing
    // chroma only when the budget cannot hold 4:2:2.
    // AC-017. The preview and the sender must agree at exact boundaries.
    CHECK(fr::choose(3440,1440,60,6469)==fr::Video);
    CHECK(fr::choose(3440,1440,60,6468)==fr::Packed);
    CHECK(fr::choose(3440,1440,60,4547)==fr::Packed);
    CHECK(fr::choose(3440,1440,60,4546)==fr::None);
    CHECK(fr::choose(3440,1440,60,8000)==fr::Video);
    CHECK(fr::choose(3840,2160,60,8000)==fr::Packed);
    CHECK(fr::choose(3840,2160,60,7000)==fr::None);
    CHECK(fr::choose(3840,2160,30,8000)==fr::Video);
    CHECK(fr::choose(3840,1600,60,8000)==fr::Packed);
    CHECK(fr::choose(0,0,0,0)==fr::None);
    CHECK(fr::choose(3440,1440,60,5000)==fr::Packed);
    CHECK(fr::choose(3440,1440,60,4000)==fr::None);
    CHECK(fr::choose(3440,1440,0,8000)==fr::None);
    CHECK(fr::choose(3440,1440,241,8000)==fr::None);
    CHECK(fr::choose(3440,1440,120,8000)==fr::None);
    CHECK(fr::choose(3440,1440,60,0)==fr::None);
    CHECK(!fr::valid({fr::signature,fr::Packed,60,16,3,1,1,0,60}));
    CHECK(!fr::valid({fr::signature,fr::Packed,60,16,2,1,1,0,0}));
    CHECK(fr::valid({fr::signature,fr::Packed,60,16,2,1,1,0,60,fr::profile(true,2)}));
    // AC-009 SDR and HDR carry their own audio layout. No inferred defaults.
    for (bool hdr : {false,true}) for (unsigned n : {0,2,6,8}) {
        auto profile=fr::profile(hdr,n);
        CHECK(fr::is_hdr(profile)==hdr && fr::channel_count(profile)==n);
        CHECK(fr::valid({fr::signature,fr::Packed,60,16,2,1,1,0,60,profile}));
        CHECK(fr::valid({fr::signature,fr::Audio,3200*n,0,0,800,1,0,0,profile})==(n!=0));
        CHECK(!fr::valid({fr::signature,fr::Audio,3200*n+4,0,0,800,1,0,0,profile}));
    }
    for (auto profile : {0u,0x10200u,0x301u,0x103u,0x209u,0xffffffffu})
        CHECK(!fr::valid({fr::signature,fr::Packed,60,16,2,1,1,0,60,profile}));
    // AC-006 Exercise every alignment and a partially filled right tile.
    for (unsigned w : {2,6,14,16,18,32,50}) {
        unsigned h=4;
        std::vector<uint8_t> raw(fr::bytes(fr::Packed,w,h));
        std::vector<uint16_t> expected(w*h*3/2), out;
        for(unsigned y=0;y<h/2;++y) for(unsigned x=0;x<w;++x)
            for(unsigned row=0;row<3;++row) {
                unsigned code=(x*291+y*429+row*910+731)%1024;
                unsigned lane=(y*((w+15)/16)+x/16)*60+row*20;
                for(unsigned i=0;i<10;++i) {
                    unsigned bit=x%16*10+i;
                    raw[lane+bit/8]|=uint8_t(((code>>i)&1)<<(bit%8));
                }
                expected[(row==2?h+y:2*y+row)*w+x]=uint16_t(code<<6);
            }
        fr::unpack(raw.data(),w,h,out);
        CHECK(out==expected);
    }
    // AC-007 Control frames never carry media.
    CHECK(fr::valid({fr::signature,fr::Speed,0,0,0,0,0,0}));
    CHECK(!fr::valid({fr::signature,fr::Speed,1,0,0,0,0,0}));
    // AC-018. Replay 62 v210 packets in a one-second burst through the
    // sender writer with a counting sink, without allocating 820 MB.
    CHECK(!fr::restart_capture(3440,1440,60,8000,60,6469));
    CHECK(!fr::restart_capture(3440,1440,60,6468,60,4547));
    CHECK(fr::restart_capture(3440,1440,60,6469,60,6468));
    CHECK(fr::restart_capture(3440,1440,60,4546,60,4547));
    CHECK(fr::restart_capture(3440,1440,60,8000,59,8000));
    uint64_t total=0;
    auto sink=[&](const void*,int size){ total+=size; };
    auto mode=fr::choose(3440,1440,60,6469);
    fr::Header burst{fr::signature,mode,fr::bytes(mode,3440,1440),3440,1440,1,1,0,60,fr::profile(true,2)};
    for (unsigned i=0;i<62;++i) {
        burst.sequence=i;
        burst.timestamp=1+i*1'000'000'000ULL/60;
        CHECK(fr::write_media(burst,&burst,sink));
    }
    CHECK(total==62ULL*(sizeof burst+burst.size) && total*8>6469'000'000ULL);
    --burst.size;
    CHECK(!fr::write_media(burst,&burst,sink));
    std::cout << "wire checks passed\n";
}
