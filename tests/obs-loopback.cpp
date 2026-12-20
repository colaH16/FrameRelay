// AC-001..003, AC-006, AC-009. Exercise the actual plugin, libobs conversion and audio mixer.
// Headless, loopback only. Never writes an OBS profile.
#include "../common/handshake.hpp"
#include <obs.h>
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
const bool sdr_output=!hdr || mismatch;
const unsigned channels=getenv("FR_CHANNELS")?std::atoi(getenv("FR_CHANNELS")):8;
const bool wider=getenv("FR_OBS71")!=nullptr;
const unsigned outputs=wider?8:mismatch?2:(channels?channels:2);
const unsigned count=hdr?300:150;
constexpr unsigned levels[]={128,340,510,710};
std::array<std::atomic_bool,300> seen{};
std::atomic<int> good{}, bad{}, visible{};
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
// AC-012/013. Emulate a legacy sender, a fragmented v4 identity and bad peers.
static bool greeting(int fd,const char *expected) {
    char request[sizeof(fr::hello)-1];
    return recv(fd,request,sizeof request,MSG_WAITALL)==sizeof request &&
           !memcmp(request,expected,sizeof request);
}
static int connect_client(int srv) {
    int fd=accept(srv,nullptr,nullptr);
    if(fd<0 || !greeting(fd,fr::hello4))return -1;
    if(getenv("FR_LEGACY")) {
        if(getenv("FR_RST")){
            linger reset{1,0};
            setsockopt(fd,SOL_SOCKET,SO_LINGER,&reset,sizeof reset);
        }
        close(fd);
        fd=accept(srv,nullptr,nullptr);
        return fd>=0 && greeting(fd,fr::hello) ? fd : -1;
    }
    auto id=fr::identity("0.1.1","5");
    write_all(fd,id.data(),5);
    usleep(10000);
    write_all(fd,id.data()+5,id.size()-5);
    return fd;
}
static std::string prop(obs_properties_t *props,const char *name) {
    auto *item=obs_properties_get(props,name);
    return item ? obs_property_description(item) : "";
}
int main(int argc,char **argv) {
    if(argc!=4)return 2;
    signal(SIGPIPE,SIG_IGN);bool speed=getenv("FR_SPEED")!=nullptr;
    bool cancel=getenv("FR_CANCEL")!=nullptr;
    bool packed=getenv("FR_PACKED")!=nullptr;
    alarm(speed?210:25);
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
        for (int fault=0;fault<3;fault++) {
            int bad_fd=accept(srv,nullptr,nullptr);
            if(bad_fd<0 || !greeting(bad_fd,fr::hello4))return 16;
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
    controls &= sender==(getenv("FR_LEGACY") ? "Windows Sender version unavailable · Protocol 3" :
                          "Windows Sender 0.1.1 · Build 5 · Protocol 4");
    double hz=0,mbps=0;
    unsigned long long gaps=999;
    controls &= sscanf(rates.c_str(),"Target 60 fps · Received %lf fps · Media %lf Mbps · Skipped video ticks %llu",
                       &hz,&mbps,&gaps)==3 && hz>0 && mbps>0 && gaps==(errors?2u:0u);
    controls &= diag.starts_with(speed||cancel||errors ? "Reconnects 1 " : "Reconnects 0 ");
    controls &= diag.find(errors?"Connection lost":"Last error: none")!=std::string::npos;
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
