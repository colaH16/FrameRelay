#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include "audio.hpp"
#include "capture.hpp"
#include "../common/wire.hpp"
#include "negotiate.hpp"

void status(std::string message);
namespace {
using namespace std::chrono_literals;
struct Socket {
    SOCKET fd;
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
};
struct Com {
    Com() {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
            throw std::runtime_error("COM initialization failed.");
    }
    ~Com() { CoUninitialize(); }
};
struct Timer {
    HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_MODIFY_STATE | SYNCHRONIZE);
    ~Timer() { if (handle) CloseHandle(handle); }
    void wait(uint64_t ns) {
        if (!handle) throw std::runtime_error("High resolution timer unavailable.");
        LARGE_INTEGER delay{};
        delay.QuadPart = -static_cast<long long>(ns/100+1);
        if (!SetWaitableTimer(handle,&delay,0,nullptr,nullptr,FALSE) ||
            WaitForSingleObject(handle,500)!=WAIT_OBJECT_0)
            throw std::runtime_error("Capture timer failed.");
    }
};
uint64_t now() {
    static const uint64_t frequency = []{
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); return uint64_t(f.QuadPart);
    }();
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    uint64_t ticks = t.QuadPart;
    return (ticks/frequency)*1'000'000'000+(ticks%frequency)*1'000'000'000/frequency;
}
sockaddr_in endpoint(const std::string& ip) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(fr::port);
    if (InetPtonA(AF_INET,ip.c_str(),&a.sin_addr)!=1 || !fr::private_ip(ntohl(a.sin_addr.s_addr)))
        throw std::runtime_error("Select a private IPv4 interface and peer.");
    return a;
}
void check_route(const sockaddr_in& local,const sockaddr_in& peer) {
    MIB_IPFORWARDROW route{};
    if (GetBestRoute(peer.sin_addr.s_addr,local.sin_addr.s_addr,&route)!=NO_ERROR ||
        route.dwForwardType!=MIB_IPROUTE_TYPE_DIRECT)
        throw std::runtime_error("Peer must be directly reachable on the selected LAN.");
    MIB_UNICASTIPADDRESS_ROW address{};
    InitializeUnicastIpAddressEntry(&address);
    address.InterfaceIndex=route.dwForwardIfIndex;
    address.Address.Ipv4=local;
    address.Address.Ipv4.sin_port=0;
    if (GetUnicastIpAddressEntry(&address)!=NO_ERROR)
        throw std::runtime_error("Selected LAN interface is not available.");
}
struct Disconnect {};
void send_all(SOCKET s, const void *data,int size) {
    auto p=static_cast<const char*>(data);
    const auto deadline=now()+750'000'000;
    while (size>0) {
        if (now() > deadline) throw Disconnect{};
        int n=send(s,p,size,0);
        if (n<=0) throw Disconnect{};
        size-=n; p+=n;
    }
}
void send_packet(SOCKET s, fr::Budget& budget, const fr::Header& h, const void* ptr) {
    if (!fr::valid(h)) throw std::runtime_error("Unsupported media packet.");
    if (!budget.accept(now(),uint32_t(sizeof(h))+h.size))
        throw std::runtime_error("Configured media limit exceeded. Stopped without reducing FPS.");
    send_all(s,&h,sizeof(h)); send_all(s,ptr,int(h.size));
}
struct SpeedRequested {};
void check_control(SOCKET fd, int timeout=0) {
    WSAPOLLFD p{fd,POLLRDNORM,0};
    int ready=WSAPoll(&p,1,timeout);
    if (!ready) return;
    char request;
    if (ready<0 || !(p.revents&POLLRDNORM) || recv(fd,&request,1,0)!=1 || request!='B')
        throw Disconnect{};
    throw SpeedRequested{};
}

// AC-007. No camera or sound resources are held during a test. Only the
// whitelisted peer can request one. It closes the connection after 180 s.
void speed_test(std::stop_token stop, SOCKET fd,const sockaddr_in& local,const sockaddr_in& peer) {
    status("LAN speed test: media paused, media limit suspended");
    const fr::Header start{fr::signature,fr::Speed,0,0,0,0,0,0};
    send_all(fd,&start,sizeof(start));
    static const char block[256*1024]{};
    auto checked=now();
    const auto cutoff=checked+182'000'000'000ULL;
    while (!stop.stop_requested() && now()<cutoff) {
        if (now()-checked>=1'000'000'000) {
            check_route(local,peer);
            checked=now();
        }
        send_all(fd,block,sizeof(block));
    }
    throw Disconnect{};
}

void capture_loop(std::stop_token stop, SOCKET s, const sockaddr_in& local,const sockaddr_in& peer,
                  uint32_t mbps,uint32_t fps) {
    Capture display;
    const uint32_t w=display.width(), h=display.height();
    auto mode=std::to_string(w)+"x"+std::to_string(h)+" target "+std::to_string(fps)+" fps";
    auto kind=fr::choose(w,h,fps,mbps);
    if (kind==fr::None) {
        std::string reason=mode+" does not fit "+std::to_string(mbps)+" Mbps or supported dimensions. Media stopped.";
        status(reason);
        fr::Header msg{fr::signature,fr::Blocked,uint32_t(reason.size()),0,0,0,0,0};
        // No capture resources have been started. Allow a measurement even
        // when the configured limit is too low for normal video.
        while (!stop.stop_requested()) {
            check_route(local,peer);
            send_all(s,&msg,sizeof(msg));
            send_all(s,reason.data(),int(reason.size()));
            for (int i=0;i<10 && !stop.stop_requested();++i) check_control(s,200);
            DEVMODEW dm{}; dm.dmSize=sizeof(dm);
            if (!EnumDisplaySettingsW(nullptr,ENUM_CURRENT_SETTINGS,&dm) ||
                dm.dmPelsWidth!=w || dm.dmPelsHeight!=h)
                throw Disconnect{};
        }
        return;
    }
    display.set_packed420(kind==fr::Packed);
    mode+=kind==fr::Packed?" 4:2:0":" 4:2:2";
    mode+=display.hdr()?" HDR PQ":" SDR Rec.709";
    // AC-009. Audio failure is local to the endpoint. Network and budget
    // errors must still interrupt the entire stream.
    std::unique_ptr<Audio> audio;
    auto channels=[&]() -> uint32_t { return audio ? audio->channels() : 0; };
    auto media_profile=[&]{ return fr::profile(display.hdr(),channels()); };
    auto mute=[&](const std::exception& error) {
        audio.reset();
        status("Capturing "+mode+" / No audio: "+error.what());
    };
    try {
        audio=std::make_unique<Audio>();
        status("Capturing "+mode+" / "+(channels()==8?"7.1":channels()==6?"5.1":"Stereo")+" 48 kHz");
    } catch (const std::runtime_error& e) { mute(e); }
    Timer timer;
    fr::Budget budget(mbps);
    std::vector<float> pcm;
    std::vector<uint8_t> image;
    uint64_t audio_seq=0, tick=0, origin=now(), last_check=origin;
    auto drain_audio=[&]{
        uint64_t stamp;
        for (int i=0;i<16 && audio;++i) {
            try {
                if (!audio->next(pcm,stamp)) break;
            } catch (const std::runtime_error& e) { mute(e); break; }
            send_packet(s,budget,{fr::signature,fr::Audio,uint32_t(pcm.size()*sizeof(float)),0,0,
                        uint32_t(pcm.size()/channels()),stamp,audio_seq++,0,media_profile()},pcm.data());
        }
    };
    while (!stop.stop_requested()) {
        check_control(s);
        const uint64_t deadline=origin+tick*1'000'000'000/fps;
        uint64_t t=now();
        // Even at low user-selected video rates, service WASAPI frequently.
        if (deadline>t+20'000'000) {
            drain_audio();
            timer.wait(10'000'000);
            continue;
        }
        if (t<deadline) timer.wait(deadline-t);
        t=now();
        if (t-last_check>1'000'000'000) { check_route(local,peer); last_check=t; }
        // Discard missed deadlines instead of burning GPU time to catch up.
        tick=(std::max)(tick, (t-origin)/1'000'000'000*fps+
                                   (t-origin)%1'000'000'000*fps/1'000'000'000);
        const bool fresh=display.next(image);
        if (!fresh && image.empty() && t-origin>3'000'000'000ULL)
            throw std::runtime_error("No desktop frames from the primary display.");
        drain_audio();
        // Desktop duplication is event driven. Repeat the last pixels on a static desktop.
        if (!image.empty()) {
            send_packet(s,budget,{fr::signature,kind,uint32_t(image.size()),w,h,1,
                        origin+tick*1'000'000'000/fps,tick,fps,media_profile()}, image.data());
        }
        ++tick;
    }
}
void handle_client(std::stop_token stop, SOCKET fd,const sockaddr_in& local,const sockaddr_in& peer,uint32_t mbps,uint32_t fps) {
    DWORD timeout=750;
    int one=1;
    if (setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout)) ||
        setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout))) return;
    setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<char*>(&one),sizeof(one));
    bool can_report = false;
    try {
        if (!fr::negotiate(fd,[&](int protocol) {
            can_report = protocol == 3;
            check_route(local,peer);
        },send_all)) return;
        can_report = true;
        try { capture_loop(stop,fd,local,peer,mbps,fps); }
        catch (const SpeedRequested&) {
            // The test stream is raw. Never inject a framed error into it.
            try { speed_test(stop,fd,local,peer); }
            catch (const std::exception& e) { status(e.what()); }
        }
    } catch (const std::exception& e) {
        std::string error=std::string(e.what()).substr(0,1024);
        status(error);
        if (!can_report) return;
        fr::Header msg{fr::signature,fr::Error,uint32_t(error.size()),0,0,0,0,0};
        try {
            send_all(fd,&msg,sizeof(msg));
            send_all(fd,error.data(),int(error.size()));
        } catch (const Disconnect&) { return; } // Retain the original tray error.
        shutdown(fd,SD_SEND);
    }
}
void listen_for_obs(std::stop_token stop,const sockaddr_in& local,const sockaddr_in& peer,uint32_t mbps,uint32_t fps) {
    Socket listener{socket(AF_INET,SOCK_STREAM,IPPROTO_TCP)};
    BOOL exclusive=TRUE;
    if (listener.fd==INVALID_SOCKET ||
        setsockopt(listener.fd,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,reinterpret_cast<char*>(&exclusive),sizeof(exclusive)) ||
        bind(listener.fd,reinterpret_cast<const sockaddr*>(&local),sizeof(local)) || listen(listener.fd,1))
        throw std::runtime_error("Cannot listen on selected IPv4 address, TCP 52110. Retrying.");
    status("Waiting for OBS on selected LAN");
    while (!stop.stop_requested()) {
        WSAPOLLFD p{listener.fd,POLLRDNORM,0};
        int result=WSAPoll(&p,1,200);
        if (!result) continue;
        if (result<0 || !(p.revents&POLLRDNORM)) throw std::runtime_error("Listener interrupted. Retrying.");
        sockaddr_in remote{}; int len=sizeof(remote);
        Socket client{accept(listener.fd,reinterpret_cast<sockaddr*>(&remote),&len)};
        if (client.fd==INVALID_SOCKET || remote.sin_addr.s_addr!=peer.sin_addr.s_addr) continue;
        std::stop_callback interrupt(stop,[fd=client.fd]{ shutdown(fd,SD_BOTH); });
        try { handle_client(stop,client.fd,local,peer,mbps,fps); }
        catch (const Disconnect&) { status("Disconnected. Waiting for OBS."); }
    }
}
}
void serve(std::stop_token stop,std::string local,std::string peer,uint32_t mbps,uint32_t fps) noexcept {
    while (!stop.stop_requested()) {
        try {
            Com com;
            listen_for_obs(stop,endpoint(local),endpoint(peer),mbps,fps);
        } catch (const std::exception& e) {
            status(e.what());
            for (int i=0;i<20 && !stop.stop_requested();++i) std::this_thread::sleep_for(100ms);
        }
    }
}
int self_test() {
    try { check_shader(); check_audio_format(); return 0; }
    catch(const std::exception& e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
}
