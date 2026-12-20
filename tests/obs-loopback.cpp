// AC-001..003. Exercise the actual plugin, libobs conversion and audio mixer.
// Headless, loopback only. Never writes an OBS profile.
#include "../common/wire.hpp"
#include <obs.h>
#include <util/platform.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#include <csignal>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <atomic>
#include <vector>

namespace {
constexpr unsigned width=3440, height=1440, count=300;
constexpr unsigned levels[]={128,340,510,710};
std::array<std::atomic_bool,count> seen{};
std::atomic<int> good{}, bad{};
int peaks[8]{};
void video(void*, video_data *frame) {
    auto *line=reinterpret_cast<uint16_t*>(frame->data[0]);
    if (!line || line[3000]>>6 < 75) return;
    for(int i=0;i<4;++i)
        if (std::abs(int(line[430+i*860]>>6)-int(levels[i]))>1) { ++bad; return; }
    auto *mid=reinterpret_cast<uint16_t*>(frame->data[0]+720*frame->linesize[0]);
    int index=((mid[0]>>6)-128+1)/2;
    if (index>=0 && index<int(count) && !seen[index].exchange(true)) ++good;
}
void audio(void*,size_t,audio_data *frame) {
    for(unsigned i=0;i<8;i++){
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
void inject(int fd) {
    std::vector<uint32_t> frame(fr::stride(width)/4*height);
    for(unsigned row=0;row<height;row++){
        auto p=frame.data()+row*fr::stride(width)/4;
        for(unsigned x=0;x<width;x+=6){
            unsigned y=levels[x/860];
            *p++=512|(y<<10)|(512<<20); *p++=y|(512<<10)|(y<<20);
            *p++=512|(y<<10)|(512<<20); *p++=y|(512<<10)|(y<<20);
        }
    }
    float tones[800][8];
    for(int i=0;i<8;i++)for(int j=0;j<800;j++)
        tones[j][i]=.02*(i+1)*sin(2*M_PI*(120+60*i)*j/48000.);
    uint64_t start=os_gettime_ns();
    for(unsigned k=0;k<count;k++){
        uint64_t stamp=start+uint64_t(k)*1000000000/60;
        os_sleepto_ns(stamp);
        frame[720*fr::stride(width)/4]=512|((128+2*k)<<10)|(512<<20);
        fr::Header v{fr::signature,fr::Video,fr::stride(width)*height,width,height,1,stamp,k};
        fr::Header a{fr::signature,fr::Audio,sizeof(tones),0,0,800,stamp,k};
        write_all(fd,&v,sizeof v); write_all(fd,frame.data(),v.size);
        write_all(fd,&a,sizeof a); write_all(fd,tones,sizeof tones);
    }
}
}
int main(int argc,char **argv) {
    if(argc!=4)return 2;
    signal(SIGPIPE,SIG_IGN);alarm(25);
    if(!obs_startup("en-US",nullptr,nullptr))return 3;
    obs_audio_info ai{48000,SPEAKERS_7POINT1};
    obs_video_info vi{argv[3],60,1,width,height,width,height,VIDEO_FORMAT_P010,0,true,
                      VIDEO_CS_2100_PQ,VIDEO_RANGE_PARTIAL,OBS_SCALE_BILINEAR};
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
    if(!src)return 7;
    auto *scene=obs_scene_create("Loopback");
    auto *item=obs_scene_add(scene,src);
    obs_source_set_audio_mixers(src,1);
    obs_add_raw_video_callback(nullptr,video,nullptr);
    obs_add_raw_audio_callback(0,nullptr,audio,nullptr);
    pollfd waiting{srv,POLLIN,0};
    if(poll(&waiting,1,200)!=0)return 9;
    obs_set_output_source(0,obs_scene_get_source(scene));
    int fd=accept(srv,nullptr,nullptr);
    char request[sizeof(fr::hello)-1];
    if(recv(fd,request,sizeof request,MSG_WAITALL)!=sizeof request ||
       memcmp(request,fr::hello,sizeof request))return 10;
    inject(fd);
    usleep(350000);
    obs_remove_raw_video_callback(video,nullptr);
    obs_remove_raw_audio_callback(0,audio,nullptr);
    obs_set_output_source(0,nullptr);
    pollfd pending{fd,POLLIN,0};
    bool closed=poll(&pending,1,1500)>0 && recv(fd,request,1,0)==0;
    close(fd);close(srv);
    obs_sceneitem_remove(item);
    obs_scene_release(scene);
    obs_source_release(src);
    obs_wait_for_destroy_queue();
    obs_shutdown();
    std::printf("PQ unique=%d/%u mismatches=%d disconnected=%d peaks:",good.load(),count,bad.load(),closed);
    bool ok=closed && good>0 && !bad;
    for(int i=0;i<8;i++){
        std::printf(" %d",peaks[i]);
        ok &= std::abs(peaks[i]-200*(i+1))<5;
    }
    std::puts("");
    return ok?0:11;
}
