// Request SDK declarations, not a minimum runtime. Probe support per socket.
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000006
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <roapi.h>
#include "automatic.hpp"
#include "readback_timer.hpp"
#include "foreground.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <future>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include "audio.hpp"
#include "capture.hpp"
#include "early_submit.hpp"
#include "window_sample.hpp"
#include "../common/wire.hpp"
#include "negotiate.hpp"
#include "listener.hpp"
#include "control.hpp"
#include "devices.hpp"
#include "rates.hpp"
#include "restart.hpp"
#include "profile.hpp"
#include "profile_writer.hpp"
#include "qpc.hpp"
#include "packet_trace.hpp"
#include "frame_trace.hpp"
#include "wgc_trace.hpp"
#include "send_buffer.hpp"
#include <atomic>
#include <optional>
#include <utility>

void status(std::string message);
void send_buffer_status(std::string message);
namespace {
using namespace std::chrono_literals;
struct Socket {
    SOCKET fd;
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
};
struct Com {
    Com() {
        if (FAILED(RoInitialize(RO_INIT_MULTITHREADED)))
            throw std::runtime_error("COM initialization failed.");
    }
    ~Com() { RoUninitialize(); }
};
struct Timer {
    HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_MODIFY_STATE | SYNCHRONIZE);
    ~Timer() { if (handle) CloseHandle(handle); }
    bool wait(uint64_t ns,HANDLE arrival=nullptr) {
        if (!handle) throw std::runtime_error("High resolution timer unavailable.");
        LARGE_INTEGER delay{};
        delay.QuadPart = -static_cast<long long>(ns/100+1);
        if (!SetWaitableTimer(handle,&delay,0,nullptr,nullptr,FALSE))
            throw std::runtime_error("Capture timer failed.");
        // Timer wins a tie. The borrowed event remains alive until return.
        const HANDLE handles[]={handle,arrival};
        const auto result=arrival ? WaitForMultipleObjects(2,handles,FALSE,500)
                                  : WaitForSingleObject(handle,500);
        if (result==WAIT_OBJECT_0) return false;
        if (arrival && result==WAIT_OBJECT_0+1) return true;
        throw std::runtime_error("Capture timer failed.");
    }
};
uint64_t now() { return fr::qpc_ns(); }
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
using fr::Disconnect;
void send_part(SOCKET s, const void *data,int size,fr::perf::WritePart* metric) {
    auto p=static_cast<const char*>(data);
    const auto deadline=now()+750'000'000;
    while (size>0) {
        if (now() > deadline) throw Disconnect{};
        int n=send(s,p,size,0);
        if (n<=0) throw Disconnect{};
        if (metric) metric->wrote(n,size);
        size-=n; p+=n;
    }
}
void send_all(SOCKET s,const void* data,int size) {
    send_part(s,data,size,nullptr);
}
struct TcpSampler {
    unsigned skipV1=0;
    fr::perf::MediaCursor cursor{};
    template<class Info> bool read(SOCKET s,ULONG version,Info& info) const noexcept {
        DWORD returned=0;
        return WSAIoctl(s,SIO_TCP_INFO,&version,sizeof(version),&info,sizeof(info),
                        &returned,nullptr,nullptr)==0 && returned>=sizeof(info);
    }
    fr::perf::Snapshot sample(SOCKET s) noexcept {
        if (!skipV1) {
            TCP_INFO_v1 v{};
            if (read(s,1,v))
                return {1,v.RttUs,v.BytesRetrans,v.TimeoutEpisodes,v.SndLimTimeRwin,
                        v.SndLimTimeCwnd,v.SndLimTimeSnd,v.ConnectionTimeMs,v.SndWnd,v.BytesInFlight};
            // Retry after a bounded interval even on a transient v1 failure.
            skipV1=255;
        } else --skipV1;
        TCP_INFO_v0 v{};
        if (read(s,0,v)) {
            return {0,v.RttUs,v.BytesRetrans,v.TimeoutEpisodes,0,0,0,v.ConnectionTimeMs,
                    v.SndWnd,v.BytesInFlight};
        }
        return {};
    }
};
void send_packet(SOCKET s, const fr::Header& h, const void* ptr,
                 TcpSampler& sampler,fr::perf::MediaWrites* metrics,int videoRepeat=-1,
                 fr::perf::Cell* accepted=nullptr) {
    if (!metrics) {
        if (!fr::write_media(h,ptr,[s](const void* p,int n){ send_all(s,p,n); }))
            throw std::runtime_error("Unsupported media packet.");
        return;
    }
    const auto start=now();
    const auto before=sampler.sample(s);
    const auto first=now();
    fr::perf::WritePart header{},body{};
    // AC-076. Also reports the bytes of a write that ends in an exception.
    struct Accepted {
        const fr::perf::WritePart &header,&body;
        fr::perf::Cell* out;
        ~Accepted() { if (out) *out=fr::perf::cell(header.bytes+body.bytes); }
    } const report{header,body,accepted};
    bool isHeader=true;
    if (!fr::write_media(h,ptr,[&](const void* p,int n) {
            auto& part=isHeader ? header : body;
            const auto begin=now();
            send_part(s,p,n,&part);
            part.ns=now()-begin;
            isHeader=false;
        }))
        throw std::runtime_error("Unsupported media packet.");
    const auto last=now();
    const auto after=sampler.sample(s);
    metrics->observe(header,body,before,after,(first-start)+(now()-last));
    if (fr::perf::tracing_packets())
        fr::perf::enqueue_packet(sampler.cursor.complete(h,first,header,body,before,after,videoRepeat));
}
struct SpeedRequested {};
bool same_display(uint32_t w,uint32_t h) {
    DEVMODEW dm{}; dm.dmSize=sizeof(dm);
    return EnumDisplaySettingsW(nullptr,ENUM_CURRENT_SETTINGS,&dm) &&
           dm.dmPelsWidth==w && dm.dmPelsHeight==h;
}

// Only the single serving thread accesses these futures. One slot per device
// bounds driver calls across timeouts and reconnects. Tasks never reference
// connection state and a slow endpoint cannot prevent the other from reporting.
std::future<std::wstring> display_job, playback_job;
struct Lookup {
    bool started=false;
    std::wstring result;

    void poll(std::future<std::wstring>& job,std::wstring (*query)(),bool expired) {
        if (!result.empty()) return;
        try {
            if (job.valid() && job.wait_for(0ms)==std::future_status::ready) {
                auto value=job.get();
                if (started) result=std::move(value); // discard old session results
            }
            if (!expired && !started) {
                if (!job.valid()) {
                    job=std::async(std::launch::async,query);
                    started=true;
                }
                return;
            }
            if (!expired && job.valid()) return;
        } catch (...) {} // Driver or worker failure affects metadata only.
        if (result.empty()) result=L"Unavailable";
    }
};

struct Session {
    std::stop_token stop;
    SOCKET fd;
    const sockaddr_in& local;
    const sockaddr_in& peer;
    int protocol;
    fr::RequestReader reader{};
    uint32_t width=0,height=0;
    Lookup display{},playback{};
    uint64_t query_deadline=0;
    bool query_display=false; // Otherwise only the playback device is queried.
    automatic::Selector selector{};
    bool app_capture=true;
    fr::CaptureState source=fr::Waiting;
    uint32_t cursors=SenderRates::default_cursors;
    uint32_t cursor_status=fr::CursorUnknown;
    // AC-176/177. Protocol 8 only. Values of the last audio report.
    uint32_t audio_state=0,audio_epoch=0;
    fr::AudioEpoch epochs{};
    fr::Request command{}; // One reconnect request, taken right after poll().
    fr::Restart audio_restart{},video_restart{};
    automatic::Target restart_target{}; // Of video_restart.

    void report(fr::Result result,uint32_t id,fr::Report data={}) {
        check_route(local,peer);
        const auto rates=current_rates();
        data.result=result; data.id=id; data.revision=rates.revision;
        data.mbps=rates.mbps; data.fps=rates.fps;
        data.width=width; data.height=height;
        if (stop.stop_requested()) throw Disconnect{};
        if (protocol>=6) {
            data.capture=rates.app_capture ? 2 : 1;
            data.active=source;
        }
        if (protocol>=7) {
            data.cursors=rates.cursors;
            data.cursor_status=cursor_status;
        }
        if (protocol>=8) {
            data.audio_state=audio_state;
            data.audio_epoch=audio_epoch;
        }
        const auto header=fr::control_header(protocol);
        send_all(fd,&header,sizeof(header));
        send_all(fd,&data,static_cast<int>(header.size));
    }

    // Report the driver that actually produced the last transmitted frame.
    // No per-frame metadata, window identifiers or extra device queries.
    void capture_state(fr::CaptureState next,uint32_t applied=fr::CursorUnknown) {
        const bool changed=source!=next;
        if (!changed && cursor_status==applied) return;
        source=next;
        cursor_status=applied;
        if (protocol>=7 || (protocol==6 && changed)) report(fr::Snapshot,0);
    }

    // AC-176. Call before the first media that depends on it. The peer plays
    // sound only while the last report says ready, in the reported generation.
    void audio_report(uint32_t state,uint32_t epoch) {
        if (audio_state==state && audio_epoch==epoch) return;
        audio_state=state;
        audio_epoch=epoch;
        if (protocol>=8) report(fr::Snapshot,0);
    }

    // AC-177. The single final answer of an accepted request, if one is open.
    void finish(fr::Restart& restart,fr::Result result) {
        if (restart) report(result,restart.finish());
    }
    void fail_restarts() {
        finish(audio_restart,fr::RestartFailed);
        finish(video_restart,fr::RestartFailed);
    }
    void expire_restarts() {
        const auto t=now();
        for (auto* restart : {&audio_restart,&video_restart})
            if (restart->expired(t)) finish(*restart,fr::RestartUnconfirmed);
    }

    void refresh(uint32_t id) {
        report(fr::Snapshot,id);
        query_display=true;
        if (!query_deadline) query_deadline=now()+5'000'000'000ULL;
    }
    // AC-175. The mix label follows a reopened device. An answer from before
    // the change is discarded.
    void refresh_playback() {
        if (protocol<8) return;
        playback={};
        query_deadline=now()+5'000'000'000ULL;
    }

    void poll_devices() {
        if (!query_deadline) return;
        if (stop.stop_requested()) throw Disconnect{};
        const bool expired=now()>=query_deadline;
        if (query_display) display.poll(display_job,display_info,expired);
        playback.poll(playback_job,audio_info,expired);
        if ((query_display && display.result.empty()) || playback.result.empty()) return;
        fr::Report info{};
        if (query_display) fr::device_text(info.display,std::move(display.result));
        fr::device_text(info.playback,std::move(playback.result));
        display={}; playback={};
        query_deadline=0;
        query_display=false;
        report(fr::Snapshot,0,info);
    }

    // Caller tears down capture only after an actual committed change.
    bool poll(int timeout=0) {
        poll_devices();
        const auto q=reader.read(fd,protocol,timeout);
        if (!q.op) return false;
        if (q.op=='B') {
            // The raw test stream leaves no room for a later answer.
            fail_restarts();
            throw SpeedRequested{};
        }
        if (q.op=='R') {
            refresh(q.id);
            return false;
        }
        const auto expected=current_rates();
        if (q.op=='U' || q.op=='V') {
            if (q.revision==expected.revision) command=q;
            else report(fr::RestartFailed,q.id);
            return false;
        }
        check_route(local,peer);
        const bool restart=fr::restart_capture(width,height,expected.fps,expected.mbps,q.fps,q.mbps);
        const bool requested=fr::requested_capture(q,expected.app_capture);
        const auto flags=protocol>=7 ? q.cursors : expected.cursors;
        const bool saved=q.revision==expected.revision &&
            fr::choose(width,height,q.fps,q.mbps)!=fr::None &&
            same_display(width,height) && !stop.stop_requested() &&
            save_remote_rates(stop,expected,q.mbps,q.fps,requested,flags);
        if (saved) {
            // Saved is an acknowledgement of persistence only. Until a new
            // frame is sent, do not claim that its cursor policy was applied.
            const auto changed=cursors ^ flags;
            if (restart || requested!=app_capture ||
                (source==fr::DesktopFrames && (changed & 1u)) ||
                (source==fr::AppFrames && (changed & 2u))) {
                source=fr::Waiting;
                cursor_status=fr::CursorUnknown;
            }
            if (requested!=app_capture) selector={};
            app_capture=requested;
            cursors=flags;
        }
        report(saved ? fr::Saved : fr::Rejected,q.id);
        return saved && restart;
    }
};

// AC-007. No camera or sound resources are held during a test. Only the
// whitelisted peer can request one. It closes the connection after 180 s.
void speed_test(std::stop_token stop, SOCKET fd,const sockaddr_in& local,const sockaddr_in& peer) {
    status("LAN speed test: media paused, testing full throughput");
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

bool capture_loop(Session& session) {
    auto stop=session.stop;
    const auto s=session.fd;
    const auto& local=session.local;
    const auto& peer=session.peer;
    auto display=std::make_unique<Capture>();
    if (stop.stop_requested()) return false;
    const uint32_t w=display->width(), h=display->height();
    const auto rates=current_rates();
    const uint32_t mbps=rates.mbps, fps=rates.fps;
    session.app_capture=rates.app_capture;
    session.cursors=rates.cursors;
    // The audio of an earlier pass has ended. Its generation is not reused.
    session.audio_state=static_cast<uint32_t>(audio_recovery::State::Opening);
    session.epochs.replaced();
    session.capture_state(fr::Waiting);
    if (session.protocol>=5 && (session.width!=w || session.height!=h)) {
        session.width=w; session.height=h;
        session.refresh(0);
    }
    auto mode=std::to_string(w)+"x"+std::to_string(h)+" target "+std::to_string(fps)+" fps";
    auto kind=fr::choose(w,h,fps,mbps);
    if (kind==fr::None) {
        std::string reason=mode+" does not fit the format selection of "+std::to_string(mbps)+" Mbps or supported dimensions. Media stopped.";
        status(reason);
        fr::Header msg{fr::signature,fr::Blocked,uint32_t(reason.size()),0,0,0,0,0};
        // No capture resources have been started. Allow a measurement even
        // when the format selection threshold is too low for normal video.
        while (!stop.stop_requested()) {
            check_route(local,peer);
            send_all(s,&msg,sizeof(msg));
            send_all(s,reason.data(),int(reason.size()));
            const auto repeat=now()+2'000'000'000;
            while (!stop.stop_requested() && now()<repeat) {
                if (session.poll(200)) return true;
                // AC-177. Nothing is captured here, so there is nothing to reopen.
                if (const auto q=std::exchange(session.command,{}); q.op)
                    session.report(fr::RestartFailed,q.id);
            }
            if (!same_display(w,h)) throw Disconnect{};
        }
        return false;
    }
    automatic::Video<Capture> video(std::move(display),kind==fr::Packed);
    // AC-176. The worker gets values only, with the settings of this moment. The
    // future inside video joins it on every way out, before COM is released.
    video.launch=[&](std::unique_ptr<Capture> old,automatic::Target target) {
        const bool cursor=SenderRates::cursor_enabled(session.cursors,bool(target));
        return std::async(std::launch::async,
            [old=std::move(old),target,cursor,w,h,hdr=video.hdr,packed=video.packed]() mutable {
                const Com com;
                return automatic::open_driver<Capture>(std::move(old),target,w,h,hdr,packed,
                    [cursor](Capture& capture) { capture.set_cursor(cursor); });
            });
    };
    const auto probe=fr::trial::probe;
    const bool synthetic=probe!=fr::trial::Probe::off;
    TcpSampler sampler;
    mode+=kind==fr::Packed?" 4:2:0":" 4:2:2";
    mode+=video.hdr?" HDR PQ":" SDR Rec.709";
    // AC-009. Audio failure is local to the endpoint. Network and packet
    // errors must still interrupt the entire stream.
    // AC-174/176. The pump opens, reads and reopens the endpoint on its own
    // worker. Only this thread sends, so the sequence and the clock continue.
    using Sound=audio_recovery::State;
    AudioPump pump;
    uint32_t audio_channels=0;
    auto media_profile=[&]{ return fr::profile(video.hdr,audio_channels); };
    std::string sound="Audio opening", last_status;
    auto announce=[&](std::string message) {
        if (last_status!=message) status(last_status=std::move(message));
    };
    // Report a new state or generation before any media that belongs to it.
    auto note_audio=[&](audio_recovery::Status snapshot) {
        auto [local_epoch,state,count]=snapshot;
        const auto before=session.audio_state;
        const auto known=session.audio_epoch;
        const auto epoch=session.epochs.update(local_epoch);
        const auto ready=static_cast<uint32_t>(Sound::Ready);
        if (state!=ready) count=0;
        if (state!=before || count!=audio_channels) {
            audio_channels=count;
            switch (static_cast<Sound>(state)) {
            case Sound::Ready:
                sound=std::string(count==8 ? "7.1" : count==6 ? "5.1" : "Stereo")+" 48 kHz";
                break;
            case Sound::Opening: sound="Audio opening"; break;
            case Sound::Unavailable: sound="No audio: no default playback device"; break;
            case Sound::Unsupported:
                sound="No audio: a 48 kHz float mix in stereo, 5.1 or 7.1 surround is required";
                break;
            default: sound="No audio: playback capture failed. Retrying"; break;
            }
        }
        session.audio_report(state,epoch);
        if (audio_recovery::refresh_mix(known,epoch,before,state)) session.refresh_playback();
    };
    Timer timer;
    std::vector<float> pcm;
    auto& selector=session.selector;
    auto select_with=[&](automatic::Selector& chosen) {
        if (!session.app_capture) {
            return chosen.display_only() && !synthetic;
        }
        const auto current=chosen.target;
        auto obs=automatic::observe(!chosen.initialized);
        const auto target=automatic::Target{reinterpret_cast<uintptr_t>(obs.window),obs.pid};
        std::optional<bool> full=false;
        if (current && obs.scene!=automatic::Scene::Fullscreen)
            full=automatic::still_full(reinterpret_cast<HWND>(current.handle),current.pid);
        const bool selected=chosen.update(obs.scene,target,full,now());
        return selected && (!synthetic || bool(chosen.target));
    };
    auto select_source=[&] { return select_with(selector); };
    // Build 35. The same rules on a copy, so that a look during the wait never
    // moves the real selection or starts its debounce. A pending leave fails.
    auto still_selected=[&] {
        auto look=selector;
        return select_with(look) && look.target && look.target==video.opened && !look.leave_at;
    };
    // Retry mode 4 only. The decision is also traced with the option off.
    const bool early_watched=fr::readback::active(fr::readback::requested,fps) &&
        fr::readback::paired && !synthetic;
    const bool early_enabled=early_watched && fr::early::requested;
    const bool early_followup=early_enabled && fr::early::followup; // Build 39.
    fr::early::Opportunity opportunity;
    // Build 38. Only observes. Destroyed before the capture on every way out.
    std::optional<fr::perf::EarlyWindow> early_window;
    if (early_enabled)
        if (auto* queue=fr::perf::early_window_queue()) early_window.emplace(*queue,&fr::qpc_ns);
    uint64_t notice_at=0;
    uint64_t audio_seq=0, tick=0, origin=now(), last_check=origin;
    // AC-030. One stream id per capture loop, including restarts after a speed test.
    namespace perf=fr::perf;
    static std::atomic<uint64_t> streams{0};
    std::optional<perf::Recorder> recorder;
    perf::Bucket sample{};
    if (perf::enabled() || perf::tracing_packets() || perf::tracing_ticks()) {
        sampler.cursor.stream=++streams;
        if (perf::tracing_packets()) {
            int bytes=0, len=sizeof(bytes);
            if (getsockopt(s,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&bytes),&len)==0
                && len==sizeof(bytes) && bytes>=0)
                sampler.cursor.sendBuffer=bytes;
            const auto& buffer=fr::send_buffer::trial;
            sampler.cursor.requestedBuffer=buffer.requested();
            sampler.cursor.effectiveBuffer=buffer.effective();
            sampler.cursor.bufferState=static_cast<int>(buffer.state());
        }
        recorder.emplace(perf::Stream{sampler.cursor.stream,w,h,fps,video.hdr,video.packed},
                         perf::clock_ns(),perf::enqueue);
    }
    using perf::Phase;
    perf::Timeline timeline(origin,fps);
    // AC-033. Phase boundaries and deadlines share the same QPC clock.
    // Close each interval once. Keep the timeline across low-FPS audio
    // service passes, even when a CSV bucket rolls over at the next tick.
    auto finish=[&](Phase phase,uint64_t begin,perf::Duration& metric) {
        if (!recorder) return;
        const auto end=now();
        metric.add(end-begin);
        timeline.span(phase,begin,end);
    };
    auto wait_until=[&](uint64_t due,HANDLE arrival=nullptr,perf::WgcEvent* row=nullptr) {
        const auto begin=now();
        if (begin>=due) return false;
        if (recorder) timeline.mark(Phase::unknown,begin);
        const bool signalled=perf::observe_wait(row,arrival!=nullptr,
            [&] { return timer.wait(due-begin,arrival); });
        if (recorder) {
            const auto end=now();
            sample.sleep.add(end-begin);
            timeline.mark(Phase::unknown,(std::min)(due,end));
            if (end>due) {
                timeline.mark(Phase::wake,end);
                sample.wake_late.add(end-due);
            }
        }
        return signalled;
    };
    auto drain_audio=[&]{
        const auto begin=recorder ? now() : 0;
        uint64_t stamp=0;
        uint32_t count=0;
        for (int i=0;i<16;++i) {
            const auto read=recorder ? now() : 0;
            uint32_t local_epoch=0;
            const bool available=pump.next(pcm,stamp,count,&local_epoch);
            finish(Phase::audio_read,read,sample.audio_read);
            if (!available) {
                note_audio(pump.status());
                // AC-177. The state is that of the reopened stream or newer. The
                // pump goes on retrying after this answer.
                if (session.audio_state>static_cast<uint32_t>(Sound::Ready))
                    session.finish(session.audio_restart,fr::RestartFailed);
                break;
            }
            // The stream may have ended since. This packet was still captured
            // from a ready one, so describe that and not the present.
            note_audio({local_epoch,static_cast<uint32_t>(Sound::Ready),count});
            const auto write=recorder ? now() : 0;
            send_packet(s,{fr::signature,fr::Audio,uint32_t(pcm.size()*sizeof(float)),0,0,
                        uint32_t(pcm.size()/count),stamp,audio_seq++,0,media_profile()},pcm.data(),
                        sampler,recorder ? &sample.audio_tcp : nullptr);
            finish(Phase::audio_send,write,sample.audio_send);
            // AC-177. AudioPump::restart() dropped everything older.
            session.finish(session.audio_restart,fr::Restarted);
        }
        if (recorder) sample.audio.add(now()-begin);
    };
    // AC-176/177. Accept before the work starts, or refuse without touching it.
    auto restart_audio=[&](uint32_t id) {
        if (session.audio_restart) {
            session.report(fr::RestartFailed,id);
            return;
        }
        session.report(fr::RestartAccepted,id);
        session.audio_restart.begin(id,now());
        pump.restart();
        note_audio(pump.status());
    };
    // Only for the target that is being captured. A pending change of target
    // must not be confirmed by the capture of another one.
    auto restart_video=[&](uint32_t id) {
        // The worker cannot inherit a live frame trace's thread-local tick.
        // Reject before touching the current capture or its diagnostics.
        if (synthetic || fr::perf::tracing_ticks() || session.video_restart ||
            !video.can_restart() || !select_source() ||
            selector.leave_at || selector.target!=video.opened || !same_display(w,h)) {
            session.report(fr::RestartFailed,id);
            return false;
        }
        session.report(fr::RestartAccepted,id);
        session.video_restart.begin(id,now());
        session.restart_target=video.opened;
        // The window refers to the capture, which another thread will close.
        if (early_window) early_window->close(perf::EarlyWindowEnd::capture_closed);
        video.restart();
        session.capture_state(fr::Waiting);
        return true;
    };
    uint64_t sentId=0;
    // AC-076. Completes a trace row on every exit from a tick.
    using perf::FrameMode;
    using perf::FrameOutcome;
    using perf::FrameStage;
    perf::FrameTimes timesBefore{};
    auto trace_mode=[&] {
        if (synthetic) return probe==fr::trial::Probe::wgc ? FrameMode::probe_wgc : FrameMode::probe_none;
        return video.opened ? FrameMode::wgc : FrameMode::dxgi;
    };
    auto close_trace=[&](perf::FrameTick& row) noexcept {
        if (row.mode==perf::absent) row.mode=perf::cell(trace_mode());
        row.times=perf::FrameTimes::of(sample).since(timesBefore);
    };
    while (!stop.stop_requested()) {
        // Build 35. Only for the wait of this iteration, whatever happens in it.
        auto chance=std::exchange(opportunity,{});
        if (recorder && perf::tracing_ticks()) timesBefore=perf::FrameTimes::of(sample);
        const auto controlStart=recorder ? now() : 0;
        const auto old_cursors=session.cursors;
        const bool old_capture=session.app_capture;
        if (session.poll()) {
            session.fail_restarts(); // Everything below is rebuilt.
            return true;
        }
        // Do not repeat an image or reuse a pending GPU copy carrying the old
        // cursor setting. Only the affected driver is rebuilt. The selector,
        // socket, audio, video clock and sequence numbers remain live.
        const auto changed_cursors=old_cursors ^ session.cursors;
        if (changed_cursors && video.discard_cursor_change((changed_cursors & 1u)!=0,
                                                            (changed_cursors & 2u)!=0)) {
            chance={};
            session.finish(session.video_restart,fr::RestartFailed);
        }
        if (old_capture!=session.app_capture) session.finish(session.video_restart,fr::RestartFailed);
        if (const auto q=std::exchange(session.command,{}); q.op=='U') restart_audio(q.id);
        else if (q.op=='V' && restart_video(q.id)) chance={};
        session.expire_restarts();
        if (recorder && !perf::enabled() && !perf::tracing_packets() && !perf::tracing_ticks())
            recorder.reset();
        finish(Phase::control,controlStart,sample.control);
        const uint64_t deadline=origin+tick*1'000'000'000/fps;
        uint64_t t=now();
        // Even at low user-selected video rates, service WASAPI frequently.
        if (deadline>t+20'000'000) {
            drain_audio();
            wait_until((std::min)(deadline,now()+uint64_t{10'000'000}));
            continue;
        }
        std::optional<perf::Bind> binding;
        if (recorder) binding.emplace(&sample);
        std::optional<perf::FrameScope<decltype(close_trace)>> trace;
        if (recorder && perf::tracing_ticks()) {
            trace.emplace(perf::enqueue_frame,close_trace);
            trace->row.start(sampler.cursor.stream,fps,tick,deadline);
        }
        auto enter=[&](FrameStage stage) { if (trace) trace->row.enter(stage); };
        auto conclude=[&](FrameOutcome outcome) { if (trace) trace->row.end(outcome); };
        auto* window=video.opened ? video.driver.get() : nullptr;
        std::optional<perf::WgcScope> wgc;
        if (trace && !synthetic) {
            if (const auto& channel=perf::wgc_channel())
                wgc.emplace(*channel,trace->row,window ? window->trace_generation() : 0);
        }
        if (trace && early_watched) trace->row.offered(chance,early_enabled);
        perf::wait_for_tick(window,t,deadline,now,wait_until,[&](uint64_t early) {
            finish(Phase::video,early,sample.prepare);
            // Build 35. Directly after the one early drain of this wait.
            if (!early_watched || !(trace || (early_enabled && chance.eligible()))) return;
            const auto pre=fr::early::attempt(chance,early_enabled,*window,tick,now(),deadline,
                []{ return now(); },[&]{ return stop.stop_requested(); },still_selected);
            if (recorder && pre.begin) timeline.span(Phase::video,pre.begin,pre.end);
            if (trace) trace->row.decided(pre,deadline);
        });
        const auto expected=tick;
        t=now();
        const auto started=recorder ? perf::clock_ns() : 0;
        if (recorder) sample.late.add(t>deadline ? t-deadline : 0);
        tick=(std::max)(tick, (t-origin)/1'000'000'000*fps+
                                   (t-origin)%1'000'000'000*fps/1'000'000'000);
        if (trace) trace->row.begin(tick,origin+tick*1'000'000'000/fps,t);
        const auto gap=recorder ? timeline.start(tick,t) : perf::Gap{};
        const bool check_mode=t-last_check>=1'000'000'000;
        if (check_mode) {
            const auto checkStart=recorder ? now() : 0;
            check_route(local,peer);
            last_check=t;
            if (!same_display(w,h)) {
                session.fail_restarts();
                conclude(FrameOutcome::reset);
                return true;
            }
            finish(Phase::control,checkStart,sample.control);
        }
        const auto poll_start=recorder ? now() : 0;
        enter(FrameStage::capture);
        auto result=video.poll(selector,select_source,t,check_mode,[&](Capture& capture,bool app) {
            capture.set_cursor(SenderRates::cursor_enabled(session.cursors,app));
        });
        finish(Phase::video,poll_start,sample.video_poll);
        if (trace) trace->row.mode=perf::cell(
            result==automatic::Result::Pending && !video.driver ? FrameMode::none : trace_mode());
        auto source_mode=perf::Mode::Waiting;
        uint64_t sent_bytes=0;
        if (result==automatic::Result::Reconfigure) {
            session.fail_restarts();
            conclude(FrameOutcome::reconfigure);
            return true;
        }
        enter(FrameStage::audio);
        drain_audio();
        auto verifyStart=recorder ? now() : 0;
        // AC-073. One more look at older GPU work, after audio and before the
        // final source check. Recording only observes the outcome.
        if (result==automatic::Result::Picture && video.opened && !synthetic) {
            const bool retrying=fr::readback::active(fr::readback::requested,fps);
            const bool delayed=retrying && fr::readback::delayed;
            const bool longer=delayed && fr::readback::four_ms;
            const bool pair=longer && fr::readback::paired;
            if (recorder) sample.retry.observe(retrying,delayed,longer,pair);
            if (trace) {
                trace->row.retry_active=retrying;
                trace->row.retry_mode=fr::readback::mode_code(retrying,delayed,longer,pair);
            }
            if (retrying) {
                enter(FrameStage::retry);
                const auto retryDue=origin+(tick+1)*1'000'000'000/fps;
                const auto pass=video.driver->readback_pass(); // A copy. The retry consumes it.
                fr::readback::Delay pause{};
                if (delayed) {
                    // AC-081. At most one wait, then the ordinary retry below.
                    pause=video.delay_readback(retryDue,[]{ return now(); },
                        [&]{ return stop.stop_requested(); },
                        [&](uint64_t ns){ return fr::readback::pause_timer(timer.handle,ns,longer); },longer);
                    if (recorder && pause.waited()) {
                        sample.control.add(pause.begin-verifyStart);
                        timeline.span(Phase::control,verifyStart,pause.begin);
                        timeline.span(Phase::retry_wait,pause.begin,pause.end);
                        verifyStart=pause.end;
                    }
                }
                uint64_t retryAt=0; // Stays 0 without older work to retry.
                auto outcome=fr::readback::Outcome::unavailable;
                if (pause.state!=fr::readback::DelayState::stopped)
                    outcome=video.retry_readback(retryDue,t,[&]{ return retryAt=now(); });
                const auto firstOutcome=outcome;
                fr::readback::Second second{};
                if (pair) {
                    // Build 33. At once, without another wait. Everything below
                    // sees one retry with its final outcome.
                    second=video.second_readback(pass,pause,firstOutcome,retryDue,t,
                        []{ return now(); },[&]{ return stop.stop_requested(); });
                    outcome=second.merged(firstOutcome);
                }
                if (recorder) {
                    sample.retry.note(outcome);
                    sample.retry.decide(pass,pause,outcome,retryDue,retryAt);
                    if (fr::readback::attempted(outcome)) {
                        finish(Phase::video,verifyStart,sample.retry.time);
                        verifyStart=now();
                    }
                }
                if (trace) {
                    trace->row.retry_result=perf::retry_cell(firstOutcome);
                    trace->row.retried(pass,pause,retryDue,retryAt);
                    if (pair) trace->row.looked_again(second,retryDue);
                }
                // AC-081. The stop may have arrived during the wait. Send nothing.
                if (delayed && stop.stop_requested()) {
                    conclude(FrameOutcome::aborted);
                    return false;
                }
                if (outcome==fr::readback::Outcome::error) {
                    result=automatic::Result::Blocked;
                    if (trace) trace->row.invalidated=2;
                }
            }
        }
        // AC-177. A failed attempt or another target ends the request. The
        // capture itself keeps following the normal rules without it.
        if (video.take_reopen_failure() ||
            (session.video_restart && video.opened!=session.restart_target))
            session.finish(session.video_restart,fr::RestartFailed);
        enter(result==automatic::Result::Picture ? FrameStage::source_check : FrameStage::report);
        if (result==automatic::Result::Blocked) {
            source_mode=perf::Mode::Blocked;
            conclude(FrameOutcome::blocked);
            session.capture_state(fr::Retrying);
            if (t>=notice_at) {
                const auto reason=video.notice();
                announce(reason+" / "+sound);
                fr::Header msg{fr::signature,fr::Blocked,uint32_t(reason.size()),0,0,0,0,0};
                send_all(s,&msg,sizeof(msg));
                send_all(s,reason.data(),int(reason.size()));
                notice_at=t+1'000'000'000;
            }
        } else if (result==automatic::Result::Picture && video.matches(selector,select_source)) {
            // Event-driven capture repeats static images only within one source.
            finish(Phase::control,verifyStart,sample.control);
            const auto send_start=recorder ? now() : 0;
            enter(FrameStage::video_write);
            const auto ordinal=sampler.cursor.ordinal;
            send_packet(s,{fr::signature,kind,uint32_t(video.image.size()),w,h,1,
                        origin+tick*1'000'000'000/fps,tick,fps,media_profile()}, video.image.data(),
                        sampler,recorder ? &sample.video_tcp : nullptr,
                        synthetic ? -1 : sample.collected ? 0 : 1, // Same rule as Recorder.
                        trace ? &trace->row.video_bytes : nullptr);
            // Build 35. The packet is complete. Uses the capture's own state,
            // never the diagnostic sample.
            if (early_watched && video.opened)
                opportunity=fr::early::after_send(video.driver->early_work(),tick!=expected,
                                                  tick,video.driver->capture_id(),early_followup);
            if (trace) {
                // The ordinal is known only if this packet entered the packet trace.
                trace->row.sent(synthetic ? FrameOutcome::synthetic :
                                sample.collected ? FrameOutcome::fresh : FrameOutcome::repeat,
                                sampler.cursor.ordinal!=ordinal ? perf::cell(sampler.cursor.ordinal)
                                                                : perf::unavailable);
                enter(FrameStage::report);
            }
            if (recorder) {
                finish(Phase::video_send,send_start,sample.send);
                if (sample.collected) sentId=sample.collected_id;
                sample.sent_id=sentId;
                sent_bytes=video.image.size();
                source_mode=video.opened ? perf::Mode::WGC : perf::Mode::DXGI;
                if (synthetic) source_mode=probe==fr::trial::Probe::wgc ?
                    perf::Mode::ProbeWgc : perf::Mode::ProbeNone;
            }
            const auto statusStart=recorder ? now() : 0;
            session.capture_state(synthetic ? fr::Waiting :
                (video.opened ? fr::AppFrames : fr::DesktopFrames),
                synthetic ? fr::CursorUnknown : video.driver->cursor_status());
            // AC-177. video.restart() dropped every older picture, so the one
            // just sent comes from the new capture.
            video.recovered();
            session.finish(session.video_restart,fr::Restarted);
            notice_at=0;
            const char* label=synthetic ? (probe==fr::trial::Probe::wgc ?
                "Synthetic WGC drain " : "Synthetic no capture ") :
                (video.opened ? "Fullscreen app " : "Display ");
            const char* cursor_note=session.cursor_status==fr::CursorUnsupported ? " / Cursor unsupported" :
                session.cursor_status==fr::CursorFailed ? " / Cursor setting failed" : "";
            announce(std::string(label)+mode+" / "+sound+cursor_note);
            finish(Phase::control,statusStart,sample.control);
        } else {
            conclude(FrameOutcome::waiting);
            if (trace && result==automatic::Result::Picture) trace->row.invalidated=1;
            enter(FrameStage::report);
            session.capture_state(fr::Waiting);
            announce("Waiting for capture / "+sound);
        }
        if (recorder) {
            if (!sent_bytes) {
                sentId=0;
                finish(Phase::control,verifyStart,sample.control);
            }
            // Close the row while this tick's sample is still complete.
            enter(FrameStage::complete);
            wgc.reset();
            trace.reset();
            recorder->record(started,tick,source_mode,sample,sent_bytes,gap);
            sample={};
        }
        ++tick;
    }
    return false;
}
void handle_client(std::stop_token stop, SOCKET fd,const sockaddr_in& local,const sockaddr_in& peer) {
    DWORD timeout=750;
    int one=1;
    if (setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout)) ||
        setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<char*>(&timeout),sizeof(timeout))) return;
    setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<char*>(&one),sizeof(one));
    bool can_report = false;
    int negotiated=0;
    try {
        if (!fr::negotiate(fd,[&](int protocol) {
            negotiated=protocol;
            can_report = protocol == 3;
            check_route(local,peer);
        },send_all)) return;
        can_report = true;
        // Only after identity: an earlier close reads as a legacy sender and
        // makes the Mac retry with an older protocol. No media was sent yet.
        auto& buffer=fr::send_buffer::trial;
        if (buffer.active()) {
            const bool ready=buffer.prepare(fd,fr::send_buffer::apply);
            send_buffer_status(buffer.text());
            if (!ready) throw Disconnect{};
        }
        Session session{stop,fd,local,peer,negotiated};
        try {
            while (!stop.stop_requested() && capture_loop(session)) check_route(local,peer);
        }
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
void listen_for_obs(std::stop_token stop,fr::Listener& listener,const sockaddr_in& peer) {
    const auto& local=listener.local;
    if (!fr::private_ip(ntohl(peer.sin_addr.s_addr)))
        throw std::runtime_error("Select a private IPv4 interface and peer.");
    const auto number=ntohs(local.sin_port);
    SOCKET listening=INVALID_SOCKET;
    if (const int error=listener.ensure(listening))
        throw std::runtime_error(fr::listen_error(number,error)+" Retrying.");
    status("Waiting for OBS on selected LAN, TCP "+std::to_string(number));
    while (!stop.stop_requested()) {
        WSAPOLLFD p{listening,POLLRDNORM,0};
        int result=WSAPoll(&p,1,200);
        if (!result) continue;
        if (result<0 || !(p.revents&POLLRDNORM)) {
            listener.interrupted();
            throw std::runtime_error("Listener interrupted. Retrying.");
        }
        sockaddr_in remote{}; int len=sizeof(remote);
        Socket client{accept(listening,reinterpret_cast<sockaddr*>(&remote),&len)};
        if (client.fd==INVALID_SOCKET || remote.sin_addr.s_addr!=peer.sin_addr.s_addr) continue;
        std::stop_callback interrupt(stop,[fd=client.fd]{ shutdown(fd,SD_BOTH); });
        try { handle_client(stop,client.fd,local,peer); }
        catch (const Disconnect&) { status("Disconnected. Waiting for OBS."); }
        if (auto& buffer=fr::send_buffer::trial; buffer.active()) {
            buffer.disconnected();
            send_buffer_status(buffer.text());
        }
    }
}
}
void serve(std::stop_token stop,fr::Binding listener,sockaddr_in peer) noexcept {
    while (!stop.stop_requested()) {
        try {
            Com com;
            listen_for_obs(stop,*listener,peer);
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
