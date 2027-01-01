// AC-174–177. Receiver-side state of the one-shot audio and video restarts.
#include "../mac/remote.hpp"
#include <cstring>
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "Failed at line " << __LINE__ << ": " #x "\n"; return 1; } } while(false)

namespace {
using namespace std::chrono_literals;
using fr::Remote;

fr::Report report(uint32_t result=fr::Snapshot,uint32_t id=0,uint32_t sound=Remote::Ready,uint32_t epoch=1)
{
    fr::Report r{result,id,7,8000,60,3440,1440,{},{},2,fr::DesktopFrames};
    r.audio_state=sound;
    r.audio_epoch=epoch;
    return r;
}

bool has(const std::string& text,const char* part) { return text.find(part)!=std::string::npos; }

struct Fixture {
    Remote remote;
    Remote::Clock::time_point now{100s};
    bool restart=false;
    Fixture() { remote.protocol=8; remote.selection_only=true; }
    bool accept(const fr::Report& r) { return remote.accept(r,restart); }
    uint32_t click(bool audio)
    {
        const auto q=remote.restart_request(audio);
        if (q.op) remote.restart_sent(q,now);
        return q.id;
    }
};
}

int main()
{
    { // Needs a known revision. One request at a time, with increasing ids.
        Fixture f;
        CHECK(!f.click(true));
        CHECK(f.accept(report()));
        CHECK(f.click(true)==1 && f.remote.pending.op=='U' && f.remote.pending.revision==7);
        CHECK(!f.click(true) && !f.click(false));
        CHECK(f.accept(report(fr::RestartAccepted,1)) && f.remote.restarting());
        CHECK(has(f.remote.restart_result,"accepted"));
        CHECK(f.accept(report(fr::Snapshot,0,Remote::Opening,2)) && f.remote.restarting());
        CHECK(f.accept(report(fr::Restarted,1,Remote::Ready,3)) && !f.remote.pending.id && !f.restart);
        CHECK(has(f.remote.restart_result,"Audio reconnected"));
        CHECK(!f.accept(report(fr::Restarted,1,Remote::Ready,3)));
        CHECK(f.click(false)==2 && f.remote.pending.op=='V');
        CHECK(f.accept(report(fr::RestartFailed,2)) && !f.remote.pending.id);
        CHECK(has(f.remote.restart_result,"Video reconnect failed"));
    }
    { // An open silent device may never produce a packet. No retry or false success.
        Fixture f;
        CHECK(f.accept(report()) && f.click(true)==1);
        CHECK(f.accept(report(fr::RestartAccepted,1)));
        CHECK(f.accept(report(fr::RestartUnconfirmed,1,Remote::Ready,2)));
        CHECK(!f.remote.pending.id && !f.restart && has(f.remote.restart_result,"unconfirmed"));
    }
    { // Older protocols never see the request and reject its results.
        for (int protocol : {5,6,7}) {
            Fixture f;
            f.remote.protocol=protocol;
            auto r=report(fr::Snapshot,0,0,0);
            if (protocol<6) r.capture=r.active=0;
            CHECK(f.accept(r) && !f.click(true) && !f.click(false));
            r.result=fr::RestartAccepted;
            r.id=1;
            CHECK(!f.accept(r));
        }
    }
    // Wrong kind, order, id or settings for a live request.
    for (uint32_t result : {uint32_t(fr::Snapshot),uint32_t(fr::Saved),uint32_t(fr::Rejected),uint32_t(fr::Restarted)}) {
        Fixture f;
        CHECK(f.accept(report()) && f.click(true)==1 && !f.accept(report(result,1)));
        CHECK(f.remote.restarting());
    }
    {
        Fixture f;
        CHECK(f.accept(report()) && f.click(true)==1);
        CHECK(!f.accept(report(fr::RestartAccepted,2)));
        auto other=report(fr::RestartAccepted,1);
        ++other.revision;
        CHECK(!f.accept(other));
        CHECK(f.accept(report(fr::RestartAccepted,1)) && !f.accept(report(fr::RestartAccepted,1)));
    }
    { // A timeout is unconfirmed, keeps the session and accepts a late answer.
        Fixture f;
        CHECK(f.accept(report()) && f.click(false)==1);
        const auto session=f.remote.session;
        CHECK(!f.remote.expire_restart(f.now+7999ms) && f.remote.expire_restart(f.now+8s));
        CHECK(!f.remote.expire_restart(f.now+9s) && f.remote.session==session && !f.remote.pending.id);
        CHECK(has(f.remote.restart_result,"unconfirmed"));
        CHECK(f.accept(report(fr::RestartAccepted,1)) && has(f.remote.restart_result,"unconfirmed"));
        CHECK(f.accept(report(fr::Restarted,1)) && has(f.remote.restart_result,"late"));
    }
    { // A stale answer cannot finish or relabel a newer request.
        Fixture f;
        CHECK(f.accept(report()) && f.click(true)==1 && f.remote.expire_restart(f.now+8s));
        CHECK(f.click(false)==2);
        const auto text=f.remote.restart_result;
        CHECK(f.accept(report(fr::RestartAccepted,1)) && f.accept(report(fr::Restarted,1)));
        CHECK(f.remote.pending.id==2 && f.remote.restart_result==text);
        CHECK(f.accept(report(fr::RestartAccepted,2)) && f.accept(report(fr::Restarted,2)));
        CHECK(has(f.remote.restart_result,"Video reconnected"));
    }
    { // Disconnecting never repeats a request. The notice survives retries.
        Fixture f;
        CHECK(f.accept(report()) && f.click(true)==1);
        f.remote.disconnect();
        f.remote.disconnect();
        CHECK(!f.remote.pending.id && !f.remote.serial && has(f.remote.restart_result,"Not sent again"));
        f.remote.forget_results();
        CHECK(f.remote.restart_result.empty());
    }
    { // Settings requests keep their own results and matching rules.
        Fixture f;
        CHECK(f.accept(report()));
        f.remote.serial=1;
        f.remote.pending={'R',1,0,0,0};
        CHECK(!f.click(true) && !f.remote.expire_restart(f.now+60s));
        CHECK(!f.accept(report(fr::Saved,1)) && !f.accept(report(fr::Restarted,1)));
        CHECK(f.accept(report(fr::Snapshot,1)) && f.click(true)==2);
    }
    { // The same channel count can be another device. Partial updates are kept.
        Fixture f;
        auto r=report();
        std::strcpy(r.display,"Screen");
        std::strcpy(r.playback,"Old mix");
        CHECK(f.accept(r) && has(f.remote.devices,"Old mix"));
        CHECK(f.accept(report(fr::Snapshot,0,Remote::Ready,2)));
        CHECK(!has(f.remote.devices,"Old mix") && has(f.remote.devices,"Refresh") && has(f.remote.devices,"Screen"));
        r=report(fr::Snapshot,0,Remote::Opening,3);
        std::strcpy(r.playback,"New mix");
        CHECK(f.accept(r) && f.accept(report(fr::Snapshot,0,Remote::Ready,4)));
        CHECK(has(f.remote.devices,"New mix") && has(f.remote.devices,"Screen"));
    }
    { // A successful retry can reuse the same generation.
        Fixture f;
        auto r=report(fr::Snapshot,0,Remote::Unavailable,2);
        std::strcpy(r.playback,"No default playback device");
        CHECK(f.accept(r) && has(f.remote.devices,"No default"));
        r=report(fr::Snapshot,0,Remote::Ready,2);
        CHECK(f.accept(r) && !has(f.remote.devices,"No default"));
        std::strcpy(r.playback,"Recovered mix");
        CHECK(f.accept(r) && has(f.remote.devices,"Recovered mix"));
        const auto floor=fr::next_audio_floor(1000,480);
        CHECK(floor==10001000-100 && floor>10001000-20833);
        CHECK(fr::next_audio_floor(UINT64_MAX-5,480)==UINT64_MAX);
    }
    { // Background retries do not alternate the label.
        Fixture f;
        CHECK(f.accept(report()) && f.remote.sound==Remote::Ready);
        CHECK(f.accept(report(fr::Snapshot,0,Remote::Opening,2)) && f.remote.sound==Remote::Opening);
        CHECK(f.accept(report(fr::Snapshot,0,Remote::Unsupported,2)) && f.remote.sound==Remote::Unsupported);
        CHECK(f.accept(report(fr::Snapshot,0,Remote::Opening,3)) && f.remote.sound==Remote::Unsupported);
        CHECK(f.accept(report(fr::Snapshot,0,Remote::Ready,4)) && f.remote.sound==Remote::Ready);
    }
    std::cout << "remote checks passed\n";
}
