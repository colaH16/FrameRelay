// AC-001..003, AC-006, AC-009. Exercise the actual plugin, libobs conversion and audio mixer.
// Headless, loopback only. Never writes an OBS profile.
#include "../common/handshake.hpp"
#include "../common/control.hpp"
#include <obs.h>
#include <util/base.h>
#include <util/platform.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#include <csignal>
#include <cmath>
#include <string>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <atomic>
#include <vector>

namespace {
constexpr unsigned width=3440, height=1440;
const bool hdr=!getenv("FR_SDR");
const bool mismatch=getenv("FR_MISMATCH")!=nullptr;
const bool build7=getenv("FR_BUILD7")!=nullptr;
const bool control=getenv("FR_CONTROL")!=nullptr;
const bool v6=control && !build7 && !getenv("FR_BUILD9");
const int wire_version=v6?6:5;
const bool sdr_output=!hdr || mismatch;
const unsigned channels=getenv("FR_CHANNELS")?std::atoi(getenv("FR_CHANNELS")):8;
const bool wider=getenv("FR_OBS71")!=nullptr;
const unsigned outputs=wider?8:mismatch?2:(channels?channels:2);
const unsigned count=hdr?300:150;
constexpr unsigned levels[]={128,340,510,710};
std::array<std::atomic_bool,300> seen{};
std::atomic<int> good{}, bad{}, visible{};
std::atomic_bool device_logged{};
log_handler_t original_log;
void *log_context;
void check_log(int level,const char *format,va_list args,void *) {
    char text[4096]{};
    va_list copy;
    va_copy(copy,args);
    std::vsnprintf(text,sizeof text,format,copy);
    va_end(copy);
    if(std::strstr(text,"PrivateMonitor") || std::strstr(text,"PrivateSpeakers"))device_logged=true;
    original_log(level,format,args,log_context);
}
int peaks[8]{};
void video(void*, video_data *frame) {
    if (!frame->data[0]) return;
    auto luma=[&](unsigned x,unsigned y) -> int {
        auto line=frame->data[0]+y*frame->linesize[0];
        return sdr_output?line[x]*4:reinterpret_cast<uint16_t*>(line)[x]>>6;
    };
    if (luma(3000,0)<75) return;
    ++visible;
    if (mismatch) return; // libobs owns the tone map and downmix.
    for(int i=0;i<4;++i)
        if (std::abs(luma(430+i*860,0)-int(levels[i]))>(hdr?1:4)) { ++bad; return; }
    int step=hdr?2:4;
    int index=(luma(0,720)-128+step/2)/step;
    if (index>=0 && index<int(count) && !seen[index].exchange(true)) ++good;
}
void audio(void*,size_t,audio_data *frame) {
    for(unsigned i=0;i<outputs;i++){
        auto *ch=reinterpret_cast<float*>(frame->data[i]);
        if(ch) for(unsigned j=0;j<frame->frames;j++)
            peaks[i]=std::max(peaks[i],int(std::abs(ch[j])*10000));
    }
}
void write_all(int fd,const void *data,size_t bytes) {
    auto p=static_cast<const char*>(data);
    while(bytes){
        ssize_t n=send(fd,p,bytes,0);
        if(n<=0) {perror("send");std::exit(8);}
        bytes-=n;p+=n;
    }
}
void inject(int fd, bool packed, unsigned frames, bool silent=false) {
    std::vector<uint32_t> frame(fr::stride(width)/4*height);
    for(unsigned row=0;row<height;row++){
        auto p=frame.data()+row*fr::stride(width)/4;
        for(unsigned x=0;x<width;x+=6){
            unsigned y=levels[x/860];
            *p++=512|(y<<10)|(512<<20); *p++=y|(512<<10)|(y<<20);
            *p++=512|(y<<10)|(512<<20); *p++=y|(512<<10)|(y<<20);
        }
    }
    std::vector<uint8_t> compact(fr::bytes(fr::Packed,width,height));
    auto set=[](uint8_t *p,unsigned i,unsigned val){
        for(unsigned b=0;b<10;b++){
            unsigned bit=i*10+b;
            p[bit/8]=(p[bit/8]&~(1u<<(bit%8)))|(((val>>b)&1)<<(bit%8));
        }
    };
    if(packed){
        for(unsigned x=0;x<width;x++){
            auto *tile=compact.data()+(x/16)*60;
            for(unsigned offset : {0,20,40})
                set(tile+offset,x%16,offset==40?512:levels[x/860]);
        }
        size_t row=((width+15)/16)*60;
        for(unsigned j=1;j<height/2;j++) memcpy(compact.data()+row*j,compact.data(),row);
    }
    std::vector<float> tones(800*channels);
    for(unsigned i=0;i<channels;i++)for(int j=0;j<800;j++)
        tones[j*channels+i]=silent ? 0 : .02*(i+1)*sin(2*M_PI*(120+60*i)*j/48000.);
    const bool gap = getenv("FR_ERRORS") && !silent;
    uint64_t start=os_gettime_ns();
    for(unsigned k=0;k<frames;k++){
        uint64_t stamp=start+uint64_t(k)*1000000000/60;
        os_sleepto_ns(stamp);
        frame[720*fr::stride(width)/4]=512|((128+(hdr?2:4)*k)<<10)|(512<<20);
        auto kind=packed?fr::Packed:fr::Video;
        if(packed) set(compact.data()+360*((width+15)/16)*60,0,128+(hdr?2:4)*k);
        fr::Header v{fr::signature,kind,fr::bytes(kind,width,height),width,height,1,stamp,k+(gap && k>=5 ? 2u : 0u),60,fr::profile(hdr,channels)};
        fr::Header a{fr::signature,fr::Audio,800*channels*4,0,0,800,stamp,k,0,v.profile};
        write_all(fd,&v,sizeof v); write_all(fd,packed?compact.data():static_cast<void*>(frame.data()),v.size);
        if(channels){ write_all(fd,&a,sizeof a); write_all(fd,tones.data(),a.size); }
    }
}
}
// AC-011. Check the loaded module identity before and during reception,
// including the state where media is paused for a test.
static bool identity(obs_source_t *src) {
    auto *props=obs_source_properties(src);
    auto *item=obs_properties_get(props,"receiver_version");
    auto *expected=getenv("FR_EXPECT_VERSION");
    std::string text=item?obs_property_description(item):"";
    bool ok=item && obs_property_get_type(item)==OBS_PROPERTY_TEXT &&
        obs_property_text_type(item)==OBS_TEXT_INFO && expected && text==expected;
    std::printf("Receiver version: %s\n", text.c_str());
    obs_properties_destroy(props);
    return ok;
}
// AC-007. A throttled loopback source tests the actual wall clock, without
// saturating the developer machine or sending any private pixels.
static bool enabled(obs_properties_t *p,const char *name) {
    auto *item=obs_properties_get(p,name);
    return item && obs_property_enabled(item);
}
static bool click(obs_source_t *src) {
    auto *p=obs_source_properties(src);
    auto *button=obs_properties_get(p,"speed");
    bool ok=button && obs_property_enabled(button);
    if(ok) obs_property_button_clicked(button,src);
    obs_properties_destroy(p);
    return ok;
}
static bool benchmark(obs_source_t *src,int fd,bool cancel) {
    if(!identity(src) || !click(src)) return false;
    char cmd{};
    if(recv(fd,&cmd,1,0)!=1 || cmd!='B')return false;
    fr::Header h{fr::signature,fr::Speed,0,0,0,0,0,0};
    write_all(fd,&h,sizeof h);
    std::array<char,12500> data{};
    uint64_t start=os_gettime_ns();
    for(int i=0;i<18200;i++){
        os_sleepto_ns(start+i*10000000ULL);
        if(i==30) {
            auto *props=obs_source_properties(src);
            auto *rate=obs_properties_get(props,"media_stats");
            bool paused=rate && std::string(obs_property_description(rate))=="Media statistics unavailable";
            auto *mode=obs_properties_get(props,"capture_mode");
            paused &= mode && std::string(obs_property_description(mode)).ends_with("Unavailable");
            if(control) paused &= !enabled(props,"remote_apply") && !enabled(props,"remote_refresh");
            obs_properties_destroy(props);
            if(!paused || !identity(src))return false;
        }
        if(cancel && i==50) {
            auto *editing=obs_source_properties(src);
            auto *draft=obs_source_get_settings(src);
            obs_data_set_string(draft,"local","127.");
            obs_property_modified(obs_properties_get(editing,"local"),draft);
            obs_data_release(draft);
            bool cancelled=obs_property_button_clicked(obs_properties_get(editing,"speed"),src);
            obs_properties_destroy(editing);
            if(!cancelled)return false;
        }
        if(send(fd,data.data(),data.size(),0)<=0)break;
    }
    usleep(100000);
    auto *props=obs_source_properties(src);
    auto *result=obs_properties_get(props,"speed_result");
    std::string msg=result?obs_property_description(result):"missing";
    std::printf("Speed result: %s\n",msg.c_str());
    obs_properties_destroy(props);
    return cancel ? msg=="Incomplete. Test cancelled." : msg.starts_with("Complete (180/180 s)");
}
// AC-012/013/014. A downgrade requires a fresh socket after a zero-byte close.
static bool greeting(int fd,const char *expected) {
    char request[sizeof(fr::hello)-1];
    return recv(fd,request,sizeof request,MSG_WAITALL)==sizeof request &&
           !memcmp(request,expected,sizeof request);
}
static int handshake(int srv,const char *expected) {
    int fd=accept(srv,nullptr,nullptr);
    return fd>=0 && greeting(fd,expected) ? fd : -1;
}
static int downgrade(int srv,int fd,const char *expected) {
    if(fd<0)return -1;
    if(getenv("FR_RST")){
        linger reset{1,0};
        setsockopt(fd,SOL_SOCKET,SO_LINGER,&reset,sizeof reset);
    }
    close(fd);
    return handshake(srv,expected);
}
static int connect_client(int srv) {
    int fd=handshake(srv,fr::hello6);
    if(!v6)fd=downgrade(srv,fd,fr::hello5);
    if(!control)fd=downgrade(srv,fd,fr::hello4);
    if(fd<0)return -1;
    if(getenv("FR_LEGACY"))return downgrade(srv,fd,fr::hello);
    auto id=v6 ? fr::identity("0.1.6","11") : control ? (build7 ? fr::identity("0.1.2","7") : fr::identity("0.1.4","9")) : fr::identity("0.1.1","5");
    write_all(fd,id.data(),5);
    usleep(10000);
    write_all(fd,id.data()+5,id.size()-5);
    return fd;
}
static std::string prop(obs_properties_t *props,const char *name) {
    auto *item=obs_properties_get(props,name);
    return item ? obs_property_description(item) : "";
}

// AC-014..017. Drive the actual deferred OBS properties and inspect every
// outbound request. Neither the preview nor a stale click may cause a write.
static void require(bool ok,const char *what) {
    if(!ok) {
        std::fprintf(stderr,"Control test failed: %s\n",what);
        std::exit(21);
    }
}
static void expect_label(obs_source_t *src,const char *key,const char *expected) {
    for(int i=0;i<100;i++) {
        auto *props=obs_source_properties(src);
        bool found=prop(props,key).find(expected)!=std::string::npos;
        obs_properties_destroy(props);
        if(found)return;
        usleep(10000);
    }
    require(false,key);
}
static void report(int fd,fr::Report r) {
    if (v6 && !r.capture) r.capture=2;
    auto header=fr::control_header(wire_version);
    write_all(fd,&header,sizeof header);
    write_all(fd,&r,header.size);
}
static void expect_request(int fd,fr::Request expected) {
    if(v6 && expected.op=='A' && !expected.capture)expected.capture=2;
    fr::Request q{};
    const auto size=fr::request_size(wire_version);
    pollfd pending{fd,POLLIN,0};
    require(poll(&pending,1,1500)>0 && recv(fd,&q,size,MSG_WAITALL)==ssize_t(size) &&
            !memcmp(&q,&expected,sizeof q),"unexpected or missing control request");
}
static void apply(obs_source_t *src,unsigned mbps,unsigned fps,const char *preview,bool fits=true,
                  obs_properties_t *props=nullptr,bool capture=true) {
    if (!props) props=obs_source_properties(src);
    require(!enabled(props,"remote_apply") && enabled(props,"remote_edit"),"initial editor state");
    require(obs_property_button_clicked(obs_properties_get(props,"remote_edit"),src),"begin edit");
    require(!enabled(props,"speed") && !enabled(props,"remote_refresh"),"protect rate edits");
    auto *draft=obs_data_create();
    obs_data_set_string(draft,"local","127.0.0.1");
    obs_data_set_string(draft,"sender","127.0.0.1");
    obs_data_set_int(draft,"remote_mbps",mbps);
    obs_data_set_int(draft,"remote_fps",fps);
    if (v6) obs_data_set_bool(draft,"remote_capture",capture);
    obs_properties_apply_settings(props,draft);
    obs_data_release(draft);
    require(prop(props,"remote_preview").find(preview)!=std::string::npos,"format preview");
    require(enabled(props,"remote_apply")==fits,"apply availability");
    obs_property_button_clicked(obs_properties_get(props,"remote_apply"),src);
    if(fits) {
        // Try even the button from before the request became pending.
        obs_property_button_clicked(obs_properties_get(props,"speed"),src);
        auto *pending=obs_source_properties(src);
        require(!enabled(pending,"speed") && !enabled(pending,"remote_apply"),"pending interlock");
        obs_properties_destroy(pending);
    }
    obs_properties_destroy(props);
}
static int exercise_control(obs_source_t *src,int srv,int fd) {
    fr::Report r{fr::Snapshot,0,23,4000,120,width,height,{},{}};
    report(fd,r);
    constexpr char reason[]="Configured media budget too low";
    fr::Header blocked{fr::signature,fr::Blocked,sizeof(reason)-1,0,0,0,0,0};
    write_all(fd,&blocked,sizeof blocked);
    write_all(fd,reason,sizeof(reason)-1);
    expect_label(src,"status","Media blocked");
    expect_label(src,"remote_rates","4000 Mbps · 120 fps");
    std::strcpy(r.display,"PrivateMonitor / 3440 × 1440 / 240 Hz / HDR");
    std::strcpy(r.playback,"PrivateSpeakers / 7.1 / 48000 Hz / 32-bit float");
    report(fd,r); // Asynchronous device data need not wait for media.
    expect_label(src,"remote_devices","PrivateMonitor");
    expect_label(src,"remote_devices","PrivateSpeakers");
    auto *settings=obs_source_get_settings(src);
    if(v6) require(obs_data_get_bool(settings,"remote_capture"),"saved app capture not loaded");
    else expect_label(src,"capture_mode","Unavailable");
    require(!std::strstr(obs_data_get_json(settings),"Private"),"device metadata in OBS settings");
    require(obs_data_get_int(settings,"remote_mbps")==4000 && obs_data_get_int(settings,"remote_fps")==120,
            "prefill from Windows");
    obs_data_release(settings);
    auto *props=obs_source_properties(src);
    require(enabled(props,"remote_refresh"),"refresh while blocked");
    obs_property_button_clicked(obs_properties_get(props,"remote_refresh"),src);
    obs_properties_destroy(props);
    expect_request(fd,{'R',1,0,0,0});
    r.id=1;
    std::strcpy(r.display,"PrivateMonitor updated");
    report(fd,r);
    expect_label(src,"remote_devices","PrivateMonitor updated");
    auto *cancel=obs_source_properties(src);
    auto *capture=obs_properties_get(cancel,"remote_capture");
    auto *edit=obs_properties_get(cancel,"remote_edit");
    require(obs_property_button_clicked(edit,src),"begin draft");
    require(bool(capture && obs_property_visible(capture))==v6,"capture option negotiation");
    require(obs_property_button_clicked(edit,src),"discard draft");
    obs_properties_destroy(cancel);
    apply(src,4000,60,"Does not fit",false);
    apply(src,5000,60,"4:2:0");
    expect_request(fd,{'A',2,23,5000,60});
    // Simulate a concurrent change on Windows. The stale revision loses.
    r.result=fr::Rejected; r.id=2; r.revision=24; r.mbps=4100;
    report(fd,r);
    expect_label(src,"remote_result","Rejected");
    expect_label(src,"remote_rates","4100 Mbps · 120 fps");
    apply(src,8000,60,"4:2:2");
    expect_request(fd,{'A',3,24,8000,60});
    r.result=fr::Saved; r.id=3; r.revision=25; r.mbps=8000; r.fps=60;
    report(fd,r);
    expect_label(src,"remote_result","Saved");
    expect_label(src,"status","Waiting for media");
    expect_label(src,"media_stats","Media statistics unavailable");
    inject(fd,false,8,true);
    expect_label(src,"status","Receiving");
    // AC-023. A failed window capture clears video, leaves the connection
    // usable and can resume the very same format without another handshake.
    if (!build7) {
        // AC-028. The released #10 receiver should show the sender's diagnostic.
        constexpr char pause[]="App capture paused - open - Creating the window capture item failed (HRESULT 0x80070005). Retrying.";
        blocked.size=sizeof(pause)-1;
        write_all(fd,&blocked,sizeof blocked);
        write_all(fd,pause,sizeof(pause)-1);
        expect_label(src,"status",pause);
        inject(fd,false,8,true);
        expect_label(src,"status","Receiving");
    }
    expect_label(src,"remote_rates","8000 Mbps · 60 fps");
    apply(src,8000,60,"4:2:2");
    expect_request(fd,{'A',4,25,8000,60});
    r.id=4; // A no-op acknowledges the same revision.
    report(fd,r);
    expect_label(src,"remote_result","Settings unchanged");
    expect_label(src,"status","Receiving");
    // AC-018. Same-format changes restart only on the previous sender.
    expect_label(src,"remote_mbps",build7 ? "Media limit" : "Format selection");
    apply(src,6469,60,"4:2:2");
    expect_request(fd,{'A',5,25,6469,60});
    r.id=5; r.revision=26; r.mbps=6469;
    report(fd,r);
    expect_label(src,"remote_result",build7 ? "Check live reception" : "Capture continues");
    if(build7) {
        expect_label(src,"status","Waiting for media");
        inject(fd,false,8,true);
    }
    expect_label(src,"status","Receiving");
    // AC-024..026. Effective mode is reported independently of saved
    // settings. Only explicit saves write. Device replies may arrive later.
    if (v6) {
        auto live=fr::Report{fr::Snapshot,0,26,6469,60,width,height,{},{},2,fr::DesktopFrames};
        report(fd,live);
        expect_label(src,"capture_mode","Display (DXGI)");
        live.active=fr::AppFrames;
        report(fd,live);
        expect_label(src,"capture_mode","Application (WGC)");
        expect_label(src,"remote_devices","PrivateMonitor updated");
        live.active=fr::Retrying;
        report(fd,live);
        expect_label(src,"capture_mode","Retrying");
        apply(src,6469,60,"4:2:2",true,nullptr,false);
        expect_request(fd,{'A',6,26,6469,60,1});
        live={fr::Saved,6,27,6469,60,width,height,{},{},1,fr::Waiting};
        report(fd,live);
        expect_label(src,"capture_mode","Waiting");
        expect_label(src,"remote_rates","Off");
        auto *saved=obs_source_get_settings(src);
        require(!obs_data_get_bool(saved,"remote_capture"),"off preference lost");
        obs_data_release(saved);
        live.result=fr::Snapshot; live.id=0; live.active=fr::DesktopFrames;
        report(fd,live);
        inject(fd,false,6,true);
        expect_label(src,"capture_mode","Display (DXGI)");
        apply(src,6469,60,"4:2:2");
        expect_request(fd,{'A',7,27,6469,60,2});
        report(fd,{fr::Saved,7,28,6469,60,width,height,{},{},2,fr::Waiting});
        expect_label(src,"capture_mode","Waiting");
        report(fd,{fr::Snapshot,0,28,6469,60,width,height,{},{},2,fr::AppFrames});
        expect_label(src,"capture_mode","Application (WGC)");
    }
    auto *writing=obs_source_properties(src);
    auto *stale=obs_source_properties(src);
    obs_property_button_clicked(obs_properties_get(stale,"remote_edit"),src);
    require(enabled(stale,"remote_apply"),"old session had active controls");
    apply(src,9000,60,"4:2:2",true,writing);
    expect_request(fd,{'A',v6?8u:6u,v6?28u:26u,9000,60});
    close(fd); // Saved on Windows, but the ACK never arrived.
    expect_label(src,"remote_result","unconfirmed");
    expect_label(src,"capture_mode","Unavailable");
    props=obs_source_properties(src);
    require(!enabled(props,"remote_apply") && !enabled(props,"remote_refresh") &&
            prop(props,"remote_devices").find("Private")==std::string::npos,"disconnect reset");
    obs_properties_destroy(props);
    fd=connect_client(srv);
    require(fd>=0,"reconnect after lost acknowledgement");
    report(fd,{fr::Snapshot,0,v6?29u:27u,9000,60,width,height,{},{}});
    inject(fd,false,8,true);
    expect_label(src,"remote_rates","9000 Mbps · 60 fps");
    obs_property_button_clicked(obs_properties_get(stale,"remote_apply"),src);
    obs_properties_destroy(stale);
    pollfd unexpected{fd,POLLIN,0};
    require(!poll(&unexpected,1,100),"automatic replay or stale click");
    return fd;
}
int main(int argc,char **argv) {
    if(argc!=4)return 2;
    signal(SIGPIPE,SIG_IGN);bool speed=getenv("FR_SPEED")!=nullptr;
    bool cancel=control || getenv("FR_CANCEL")!=nullptr;
    bool packed=getenv("FR_PACKED")!=nullptr;
    alarm(speed?210:getenv("FR_ERRORS")?40:25);
    if(control) {
        base_get_log_handler(&original_log,&log_context);
        base_set_log_handler(check_log,nullptr);
    }
    if(!obs_startup("en-US",nullptr,nullptr))return 3;
    if (channels!=0 && channels!=2 && channels!=6 && channels!=8) return 15;
    obs_audio_info ai{48000,outputs==2?SPEAKERS_STEREO:outputs==6?SPEAKERS_5POINT1:SPEAKERS_7POINT1};
    obs_video_info vi{argv[3],60,1,width,height,width,height,sdr_output?VIDEO_FORMAT_NV12:VIDEO_FORMAT_P010,0,true,
                      sdr_output?VIDEO_CS_709:VIDEO_CS_2100_PQ,VIDEO_RANGE_PARTIAL,OBS_SCALE_BILINEAR};
    if(!obs_reset_audio(&ai)||obs_reset_video(&vi))return 4;
    obs_set_video_levels(300,1000);
    int srv=socket(AF_INET,SOCK_STREAM,0),one=1;
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    addr.sin_port=htons(fr::port);
    setsockopt(srv,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);
    if(bind(srv,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))||listen(srv,1))return 5;
    obs_module_t *mod=nullptr;
    if(obs_open_module(&mod,argv[1],argv[2])||!obs_init_module(mod))return 6;
    auto *d=obs_data_create();
    obs_data_set_string(d,"local","127.0.0.1");
    obs_data_set_string(d,"sender","127.0.0.1");
    auto *src=obs_source_create("framerelay","Test",d,nullptr);
    obs_data_release(d);
    if(!src || !identity(src))return 7;
    auto *scene=obs_scene_create("Loopback");
    auto *item=obs_scene_add(scene,src);
    obs_source_set_audio_mixers(src,1);
    obs_add_raw_video_callback(nullptr,video,nullptr);
    obs_add_raw_audio_callback(0,nullptr,audio,nullptr);
    pollfd waiting{srv,POLLIN,0};
    if(poll(&waiting,1,200)!=0)return 9;
    obs_set_output_source(0,obs_scene_get_source(scene));
    bool errors=getenv("FR_ERRORS")!=nullptr;
    if(errors) {
        for (int protocol : {6,5,4}) for (int fault=0;fault<3;fault++) {
            int bad_fd=handshake(srv,fr::hello6);
            if(protocol<6)bad_fd=downgrade(srv,bad_fd,fr::hello5);
            if(protocol==4)bad_fd=downgrade(srv,bad_fd,fr::hello4);
            if(bad_fd<0)return 16;
            auto bad_id=fr::identity("1.2.3","7");
            bad_id[0]='?';
            if(fault==2) {
                // The client must time out even if no bytes arrive.
                pollfd dropped{bad_fd,POLLIN,0};
                if(poll(&dropped,1,6500)<=0)return 17;
            } else write_all(bad_fd,bad_id.data(),fault==0?5:bad_id.size());
            close(bad_fd);
            usleep(180000);
            auto *props=obs_source_properties(src);
            auto diagnostic=prop(props,"diagnostics");
            std::printf("Fault: %s\n",diagnostic.c_str());
            if(diagnostic.find(fault==2?"timed out":"Invalid or incomplete")==std::string::npos ||
               prop(props,"sender_version")!="Windows Sender not connected")return 18;
            obs_properties_destroy(props);
        }
    }
    int fd=connect_client(srv);
    if(fd<0)return 10;
    if(control)fd=exercise_control(src,srv,fd);
    if(errors){
        inject(fd,packed,10,true);
        usleep(100000);
        close(fd);
        fd=connect_client(srv);
        if(fd<0)return 19;
    }
    if(speed || cancel) {
        inject(fd,packed,15,true); // Peaks must come from the resumed stream.
        usleep(100000);
        if(!benchmark(src,fd,cancel))return 12;
        close(fd);
        if(poll(&waiting,1,4000)<=0)return 13;
        fd=connect_client(srv);
        if(fd<0)return 14;
        if(control)report(fd,{fr::Snapshot,0,v6?29u:27u,9000,60,width,height,{},{}});
    }
    // Only count frames after the connection has been re-established.
    for (auto &flag : seen) flag = false;
    good = visible = 0;
    inject(fd,packed,count);
    usleep(350000);
    if(cancel) {
        // Rebuild after Cancel with a still-uncommitted address and a live
        // connection. Even a stale Start click must not hit the old address.
        auto *rebuilt=obs_source_properties(src);
        auto *button=obs_properties_get(rebuilt,"speed");
        if(!button || obs_property_button_clicked(button,src))return 20;
        auto *draft=obs_source_get_settings(src);
        obs_data_set_string(draft,"local","127.0.0.1");
        obs_property_modified(obs_properties_get(rebuilt,"local"),draft);
        obs_data_release(draft);
        obs_properties_destroy(rebuilt);
    }
    auto *props=obs_source_properties(src);
    auto *status=obs_properties_get(props,"status");
    auto *speed_button=obs_properties_get(props,"speed");
    std::string msg=status?obs_property_description(status):"";
    bool controls=identity(src) && speed_button && obs_property_enabled(speed_button);
    auto rates=prop(props,"media_stats");
    auto sender=prop(props,"sender_version");
    auto diag=prop(props,"diagnostics");
    std::printf("Peer: %s\nStats: %s\nDiagnostic: %s\n",sender.c_str(),rates.c_str(),diag.c_str());
    controls &= sender==(v6 ? "Windows Sender 0.1.6 · Build 11 · Protocol 6" : control ? (build7 ? "Windows Sender 0.1.2 · Build 7 · Protocol 5" :
                                     "Windows Sender 0.1.4 · Build 9 · Protocol 5") :
                          getenv("FR_LEGACY") ? "Windows Sender version unavailable · Protocol 3" :
                          "Windows Sender 0.1.1 · Build 5 · Protocol 4");
    if(control)controls &= prop(props,"remote_rates").find("9000 Mbps · 60 fps")!=std::string::npos;
    else controls &= !enabled(props,"remote_apply") && !enabled(props,"remote_refresh");
    double hz=0,mbps=0;
    unsigned long long gaps=999;
    controls &= sscanf(rates.c_str(),"Target 60 fps · Received %lf fps · Media %lf Mbps · Skipped video ticks %llu",
                       &hz,&mbps,&gaps)==3 && hz>0 && mbps>0 && gaps==(errors?2u:0u);
    controls &= diag.starts_with(control ? "Reconnects 2 " : speed||cancel||errors ? "Reconnects 1 " : "Reconnects 0 ");
    if(!control)controls &= diag.find(errors?"Connection lost":"Last error: none")!=std::string::npos;
    controls &= msg.find(hdr?"HDR PQ":"SDR Rec.709")!=std::string::npos;
    controls &= msg.find(channels==8?"7.1":channels==6?"5.1":channels?"Stereo 2.0":"No audio")!=std::string::npos;
    if (channels && outputs!=channels) controls &= msg.find("channel layout")!=std::string::npos;
    if (hdr && mismatch) controls &= msg.find("color space")!=std::string::npos;
    std::printf("Status: %s\n",msg.c_str());
    obs_properties_destroy(props);
    if(errors) {
        // An edited IP must not cause the statistics refresh to rebuild
        // the dialog. The underlying rates must still decay during a stall.
        auto *editing=obs_source_properties(src);
        auto *draft=obs_data_create();
        obs_data_set_string(draft,"local","127.0.0.1");
        obs_data_set_string(draft,"sender","127.");
        controls &= !obs_property_modified(obs_properties_get(editing,"sender"),draft);
        obs_data_release(draft);
        // Even a stale Start button must not send a test request to the old IP.
        controls &= !obs_property_button_clicked(obs_properties_get(editing,"speed"),src);
        std::atomic_uint updates{0};
        auto count_updates=+[](void *opaque,calldata_t *) { ++*static_cast<std::atomic_uint *>(opaque); };
        auto *signals=obs_source_get_signal_handler(src);
        signal_handler_connect(signals,"update_properties",count_updates,&updates);
        usleep(2100000);
        controls &= updates.load()==0;
        obs_properties_destroy(editing);
        usleep(200000);
        controls &= updates.load()>0;
        signal_handler_disconnect(signals,"update_properties",count_updates,&updates);
        auto *idle=obs_source_properties(src);
        auto stalled=prop(idle,"media_stats");
        std::printf("Stalled: %s\n",stalled.c_str());
        controls &= stalled.find("Received 0.0 fps · Media 0.00 Mbps · Skipped video ticks 2")!=std::string::npos;
        obs_properties_destroy(idle);
    }
    obs_remove_raw_video_callback(video,nullptr);
    obs_remove_raw_audio_callback(0,audio,nullptr);
    obs_set_output_source(0,nullptr);
    pollfd pending{fd,POLLIN,0};
    char extra{};
    bool closed=poll(&pending,1,1500)>0 && recv(fd,&extra,1,0)==0;
    close(fd);close(srv);
    obs_sceneitem_remove(item);
    obs_scene_release(scene);
    obs_source_release(src);
    obs_wait_for_destroy_queue();
    obs_shutdown();
    if(control)require(!device_logged,"device metadata in libobs logs");
    std::printf("%s %s=%d/%u mismatches=%d disconnected=%d peaks:",hdr?"PQ":"SDR",
                mismatch?"visible":"unique",mismatch?visible.load():good.load(),count,bad.load(),closed);
    bool ok=closed && controls && !bad && (mismatch?visible>0:good>=int(count)*95/100);
    for(unsigned i=0;i<outputs;i++){
        std::printf(" %d",peaks[i]);
        if (wider && channels==2) {
            if(i<2) ok &= peaks[i]>0;
        } else if (mismatch) ok &= channels?peaks[i]>0:peaks[i]==0;
        else ok &= std::abs(peaks[i]-(channels?200*int(i+1):0))<5;
    }
    std::puts("");
    return ok?0:11;
}
