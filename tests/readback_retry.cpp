// AC-073/074 and AC-080..082. Drives the production retry policy and its diagnostics without
// Windows or a GPU.
#include "../windows/early_submit.hpp"
#include "../windows/automatic.hpp"
#include "../windows/profile.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)

using fr::readback::Outcome;
using fr::readback::guard_ns;

namespace {
// Same ring, pass and collection code as Capture. Only Map is simulated.
struct Fake {
    static constexpr std::size_t capacity=4;
    static inline int last_id=0, error_id=0;
    static inline std::size_t discarded=0;
    static inline bool produce=true;
    static inline uint64_t clock=0; // Time of a missed first pass.
    static inline std::set<int> done;
    static inline std::vector<int> mapped;

    std::array<int,capacity> slots{};
    std::size_t oldest=0, pending=0;
    fr::readback::Pass pass;

    Fake()=default;
    explicit Fake(void*) {}
    uint32_t width() const { return 3440; }
    uint32_t height() const { return 1440; }
    bool hdr() const { return true; }
    bool source_current() const { return true; }
    void set_packed420(bool) {}
    bool collect(std::vector<uint8_t>& out,std::size_t count) {
        return fr::readback::collect_newest(oldest,pending,count,capacity,
            [&](std::size_t slot,std::size_t older) {
                const int id=slots[slot];
                mapped.push_back(id);
                if (id==error_id) throw automatic::CaptureError("Map failed",0x887A0005u);
                if (!done.contains(id)) return false;
                out.assign(1,static_cast<uint8_t>(id));
                discarded+=older;
                return true;
            });
    }
    void next(std::vector<uint8_t>& out) {
        pass.begin();
        bool submitted=false;
        if (produce && pending<capacity) {
            slots[(oldest+pending++)%capacity]=++last_id;
            submitted=true;
        }
        const bool fresh=collect(out,pending);
        pass.finish(fresh,pending,submitted,clock);
    }
    const fr::readback::Pass& readback_pass() const { return pass; }
    bool retry_readback(std::vector<uint8_t>& out) {
        const auto count=pass.take();
        if (!count) return false;
        if (collect(out,count)) return true;
        pass.retry_busy(count);
        return false;
    }
    bool repeat_readback(std::vector<uint8_t>& out) {
        return pass.take_repeat() && collect(out,1);
    }
};

std::array<fr::perf::Row,4> rows{};
std::size_t row_count=0;
void sink(const fr::perf::Row& row) noexcept { rows.at(row_count++)=row; }

// The last n columns, including the preceding comma.
std::string last(const std::string& line,int n) {
    auto at=line.size();
    for (int i=0;i<n;++i) at=line.rfind(',',at-1);
    return line.substr(at);
}
// Build 27 appended 28 columns behind the twelve of AC-074.
constexpr int added=28;
std::string tail(const std::string& line) {
    const auto both=last(line,12+added);
    return both.substr(0,both.size()-last(line,added).size())+'\n';
}

void options() {
    using fr::trial::Mode;
    using fr::trial::parse;
    CHECK(!fr::readback::requested && !parse(L"").retryReadback && !parse(L"--profile").retryReadback);
    const auto plain=parse(L"--retry-readback");
    CHECK(plain.retryReadback && !plain.profile && !plain.invalid && plain.mode==Mode::interval8);
    for (auto s:{L"--profile --send-buffer-mib 256 --retry-readback",
                 L"--profile --retry-readback --send-buffer-mib 256",
                 L"--retry-readback --profile --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.retryReadback && o.profile && !o.invalid && o.sendBufferMib==256);
    }
    const auto trial=parse(L"--profile --wgc-12ms --retry-readback");
    CHECK(trial.retryReadback && trial.profile && trial.mode==Mode::interval12);
    for (auto s:{L" --retry-readback",L"--retry-readback ",L"--retry-readbacks",L"--retry-readback=1",
                 L"--retry-readback --retry-readback",L"--retry-readback --profile --retry-readback",
                 L"--profile --retry-readback --send-buffer-mib 256 --retry-readback",
                 L"--retry-readback --send-buffer-mib 256",L"--self-test --retry-readback",
                 L"--retry-readback --self-test",L"--profile --probe-none --retry-readback",
                 L"--profile --probe-wgc --retry-readback --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.retryReadback && !o.profile);
    }
    // Several megabytes of duplicates must not deepen the recursion.
    std::wstring repeated;
    for (int i=0;i<200'000;++i) repeated+=L" --retry-readback";
    for (const auto& s:{repeated.substr(1),L"--profile"+repeated,
                        repeated.substr(1)+L" --profile",
                        L"--profile"+repeated+L" --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.retryReadback && !o.profile);
    }
}

// AC-080. Same positions as the immediate option, but never both.
void delayed_options() {
    using fr::trial::Mode;
    using fr::trial::parse;
    CHECK(!fr::readback::delayed && !parse(L"").retryReadbackDelayed);
    CHECK(!parse(L"--retry-readback").retryReadbackDelayed);
    const auto plain=parse(L"--retry-readback-delayed");
    CHECK(plain.retryReadbackDelayed && !plain.retryReadback && !plain.profile && !plain.invalid);
    CHECK(plain.mode==Mode::interval8 && !plain.sendBufferMib);
    for (auto s:{L"--profile --send-buffer-mib 256 --retry-readback-delayed",
                 L"--profile --retry-readback-delayed --send-buffer-mib 256",
                 L"--retry-readback-delayed --profile --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.retryReadbackDelayed && !o.retryReadback && o.profile && !o.invalid && o.sendBufferMib==256);
    }
    const auto trial=parse(L"--profile --wgc-12ms --retry-readback-delayed");
    CHECK(trial.retryReadbackDelayed && trial.profile && trial.mode==Mode::interval12);
    std::wstring repeated;
    for (int i=0;i<200'000;++i) repeated+=L" --retry-readback-delayed";
    const std::wstring huge=L"--profile"+repeated;
    for (std::wstring_view s:{std::wstring_view(huge),
            std::wstring_view(L" --retry-readback-delayed"),std::wstring_view(L"--retry-readback-delayed "),
            std::wstring_view(L"--retry-readback-delay"),std::wstring_view(L"--retry-readback-delayed=1"),
            std::wstring_view(L"--retry-readback -delayed"),
            std::wstring_view(L"--retry-readback-delayed --retry-readback-delayed"),
            std::wstring_view(L"--retry-readback --retry-readback-delayed"),
            std::wstring_view(L"--retry-readback-delayed --retry-readback"),
            std::wstring_view(L"--retry-readback --profile --retry-readback-delayed"),
            std::wstring_view(L"--retry-readback-delayed --profile --retry-readback"),
            std::wstring_view(L"--retry-readback-delayed --send-buffer-mib 256"),
            std::wstring_view(L"--self-test --retry-readback-delayed"),
            std::wstring_view(L"--profile --probe-none --retry-readback-delayed"),
            std::wstring_view(L"--retry-readback-delayed --profile --probe-wgc")}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.retryReadback && !o.retryReadbackDelayed && !o.profile);
    }
}

// AC-120. Slot 3 holds the early submission. Only a different, regular
// candidate can put another job behind it at slot 0 on this tick.
void early_ring() {
    using namespace fr::readback;
    for (bool regular : {false,true}) {
        for (bool earlyReady : {false,true}) {
            for (bool regularReady : {false,true}) {
                std::size_t oldest=3, pending=regular ? 2 : 1;
                std::vector<std::size_t> visited;
                const bool fresh=collect_newest(oldest,pending,pending,4,
                    [&](std::size_t slot,std::size_t) {
                        visited.push_back(slot);
                        return slot==3 ? earlyReady : regularReady;
                    });
                CHECK(visited.front()==(regular ? 0u : 3u));
                Pass pass;
                pass.finish(fresh,pending,regular,100);
                if (regular && regularReady) {
                    CHECK(fresh && !pending && oldest==1 && visited.size()==1);
                } else if (earlyReady) {
                    CHECK(fresh && pending==std::size_t(regular) && !oldest);
                } else {
                    CHECK(!fresh && oldest==3 && pass.prior()==1);
                    CHECK(pass.eligible()==regular);
                    const auto count=pass.take();
                    CHECK(!pass.take());
                    CHECK(collect_newest(oldest,pending,count,4,
                        [](std::size_t slot,std::size_t) { CHECK(slot==3); return true; }));
                    CHECK(!oldest && pending==std::size_t(regular));
                }
                CHECK(!pass.prior());
            }
        }
    }
}

// AC-116. The modifier is never a standalone mode. Profile and trace
// options must keep their existing validation even in an early launch.
void early_options() {
    using namespace fr::trial;
    const std::wstring pair=L"--retry-readback-pair-4ms";
    const std::wstring flag=L"--wgc-early-submit";
    CHECK(!parse(L"").wgcEarlySubmit && !parse(pair).wgcEarlySubmit);
    const auto live=parse(pair+L" "+flag);
    CHECK(!live.invalid && !live.profile && live.retryReadbackPair4ms && live.wgcEarlySubmit);
    const auto prefix=L"--profile --send-buffer-mib 256 "+pair+L" ";
    const auto cmd=prefix+flag;
    for (auto suffix : {L"",L" --frame-trace",L" --gpu-trace fence --frame-trace",
                       L" --gpu-trace baseline --frame-trace"}) {
        const auto a=parse(L"--profile --send-buffer-mib 256 "+pair+suffix);
        const auto b=parse(cmd+suffix);
        CHECK(!a.invalid && !b.invalid && !a.wgcEarlySubmit && b.wgcEarlySubmit);
        CHECK(b.profile && b.retryReadbackPair4ms && b.sendBufferMib==256);
        CHECK(a.mode==b.mode && a.frameTrace==b.frameTrace && a.gpuTrace==b.gpuTrace);
    }
    for (auto bad : {L"",L"--profile ",L"--retry-readback ",L"--retry-readback-delayed ",
                    L"--retry-readback-delayed-4ms ",L"--profile --probe-none --retry-readback-pair-4ms ",
                    L"--profile --probe-wgc --retry-readback-pair-4ms "})
        CHECK(parse(bad+flag).invalid);
    for (auto bad : {L" --wgc-early-submit",L" --retry-readback",L" --gpu-trace fence",
                    L" --wgc-trace --gpu-trace baseline --frame-trace",L"x",L"=1"})
        CHECK(parse(cmd+bad).invalid);
    std::wstring many=cmd;
    for (int i=0;i<800;++i) many+=L" "+flag;
    CHECK(parse(many).invalid);
}

// AC-117/118. A qualifying send can only fill the slot before the very
// next tick of this capture. Mutation of the held image is the commit point.
void early_policy() {
    using namespace fr::early;
    CHECK(!Opportunity{}.known() && !Attempt{}.submitted());
    static_assert(has_slack(1,12'000'001) && !has_slack(1,12'000'000));
    static_assert(!has_slack(2,1) && !has_slack(1,1));
    for (unsigned mask=0;mask<256;++mask) {
        Work w{};
        w.empty=(mask&1)!=0;
        w.copied=(mask&2)!=0;
        w.submitted=(mask&4)!=0;
        w.fresh=(mask&8)!=0;
        w.early=(mask&16)!=0;
        w.dirty=(mask&32)!=0;
        w.pending=(mask&64)!=0;
        auto op=after_send(w,(mask&128)!=0,23,8);
        CHECK(op.known() && op.eligible()==(mask==9));
    }
    struct Driver {
        bool held=true;
        unsigned visited=0, submitted=0;
        Skip validation=Skip::none;
        uint64_t capture_id() const { return 8; }
        bool holds_frame() const { return held; }
        unsigned early_depth() const { return submitted; }
        Skip submit_early(Gate permit) {
            ++visited;
            if (validation==Skip::unavailable) return validation;
            auto s=validation==Skip::none ? permit() : validation;
            if (s!=Skip::late) held=false;
            if (s==Skip::none) ++submitted;
            return s;
        }
    };
    static constexpr uint64_t due=22'000'000, limit=due-12'000'000;
    const auto run=[&](Skip expected, bool enabled=true, uint64_t drained=limit-10,
                       uint64_t checked=limit, int cancelAt=0, Skip validation=Skip::none) {
        Work w{};
        w.empty=w.fresh=true;
        Driver d;
        d.held=expected!=Skip::no_frame;
        d.validation=validation;
        const bool held=d.held;
        unsigned targets=0;
        int stops=0;
        auto op=after_send(w,false,23,8);
        auto apply=[&](uint64_t tick) {
            return attempt(op,enabled,d,tick,drained,due,[&]{return checked;},
                [&]{ return ++stops==cancelAt; },
                [&]{ ++targets; return expected!=Skip::target; });
        };
        CHECK(apply(25).skip==Skip::changed);
        op.capture=9;
        CHECK(apply(24).skip==Skip::changed);
        op.capture=8;
        CHECK(!d.visited && !targets && !stops);
        const auto a=apply(24);
        CHECK(a.skip==expected && a.submitted()==(expected==Skip::none));
        CHECK(d.submitted==unsigned(a.submitted()) && d.visited<=1 && targets<=1);
        const bool cleared=a.submitted() || expected==Skip::target || cancelAt==2 ||
            expected==Skip::source || expected==Skip::invalid;
        CHECK(d.held==(held && !cleared));
        if (a.submitted()) {
            CHECK(a.checked==limit && !d.held && targets==1 && stops==2);
            CHECK(apply(24).skip==Skip::no_frame && d.submitted==1);
        }
        if (!enabled || !held || drained>limit) CHECK(!targets && !d.visited && !stops);
    };
    run(Skip::none);
    run(Skip::disabled,false);
    run(Skip::no_frame);
    run(Skip::no_slack,true,limit+1,limit+1);
    run(Skip::late,true,limit,limit+1);
    run(Skip::target);
    run(Skip::stopped,true,limit,limit,1);
    run(Skip::stopped,true,limit,limit,2);
    for (auto s:{Skip::unavailable,Skip::source,Skip::invalid})
        run(s,true,limit,limit,0,s);
}

// Build 33 has a distinct launch mode. No trace is required to select it.
void paired_options() {
    using namespace fr::trial;
    constexpr auto flag=L"--retry-readback-pair-4ms";
    static_assert(!parse(L"").retryReadbackPair4ms);
    static_assert(!parse(L"--retry-readback-delayed-4ms").retryReadbackPair4ms);
    constexpr auto standalone=parse(flag);
    static_assert(!standalone.invalid && standalone.retryReadbackPair4ms && !standalone.profile);
    for (auto command:{L"--profile --send-buffer-mib 256 --retry-readback-pair-4ms",
                       L"--profile --retry-readback-pair-4ms --send-buffer-mib 256",
                       L"--retry-readback-pair-4ms --profile --send-buffer-mib 256"}) {
        for (auto trace:{L"",L" --frame-trace",L" --gpu-trace baseline --frame-trace",
                         L" --gpu-trace fence --frame-trace"}) {
            const auto opt=parse(std::wstring(command)+trace);
            CHECK(!opt.invalid && opt.retryReadbackPair4ms && opt.profile && opt.sendBufferMib==256);
            CHECK(opt.frameTrace==(*trace!=0));
            CHECK(opt.gpuTrace==(std::wstring_view(trace).find(L"fence")!=std::wstring_view::npos ?
                  GpuTrace::fence : std::wstring_view(trace).find(L"baseline")!=std::wstring_view::npos ?
                  GpuTrace::baseline : GpuTrace::off));
        }
    }
    for (auto other:{L"--retry-readback",L"--retry-readback-delayed",
                     L"--retry-readback-delayed-4ms",L"--retry-readback-pair-4ms"}) {
        CHECK(parse(std::wstring(flag)+L" --profile "+other).invalid);
        CHECK(parse(std::wstring(other)+L" --profile "+flag).invalid);
    }
    for (auto bad:{L"--retry-readback-pair-4ms --profile --probe-wgc",
                   L"--profile --probe-none --retry-readback-pair-4ms",
                   L"--profile --retry-readback-pair-4ms --wgc-trace --gpu-trace baseline --frame-trace",
                   L"--profile --gpu-trace fence --retry-readback-pair-4ms --frame-trace",
                   L"--profile --retry-readback-pair-4ms --gpu-trace fence",
                   L"--retry-readback-pair-4ms --frame-trace",L"--retry-readback-pair-4ms "})
        CHECK(parse(bad).invalid);
}

// AC-099/100. Keep all launch profiles distinct, including unprofiled use.
void four_ms_options() {
    using fr::trial::parse;
    using fr::readback::timeout_ms;
    static_assert(!parse(L"").retryReadbackDelayed4ms);
    static_assert(!parse(L"--retry-readback-delayed").retryReadbackDelayed4ms);
    static_assert(fr::readback::mode_code(true,true,true)==3);
    static_assert(timeout_ms(1,false)==2 && timeout_ms(1'000'000,false)==2);
    static_assert(timeout_ms(1,true)==2 && timeout_ms(1'000'000,true)==2);
    static_assert(timeout_ms(1'000'001,true)==3 && timeout_ms(2'000'001,true)==4);
    static_assert(timeout_ms(3'000'000,true)==4 && timeout_ms(3'000'001,true)==5);
    static_assert(timeout_ms(4'000'000,true)==5 && timeout_ms(UINT64_MAX,true)==5);
    auto standalone=parse(L"--retry-readback-delayed-4ms");
    CHECK(!standalone.invalid && !standalone.profile && standalone.retryReadbackDelayed4ms);
    CHECK(!standalone.retryReadbackDelayed && !standalone.retryReadback);
    for (auto s:{L"--profile --send-buffer-mib 256 --retry-readback-delayed-4ms --gpu-trace baseline --frame-trace",
                 L"--retry-readback-delayed-4ms --profile --send-buffer-mib 256 --gpu-trace baseline --frame-trace",
                 L"--profile --retry-readback-delayed-4ms --send-buffer-mib 256 --gpu-trace baseline --frame-trace"}) {
        auto o=parse(s);
        CHECK(!o.invalid && o.profile && o.frameTrace && o.sendBufferMib==256);
        CHECK(o.retryReadbackDelayed4ms && !o.retryReadbackDelayed && !o.retryReadback);
        CHECK(!o.wgcTrace && o.gpuTrace==fr::trial::GpuTrace::baseline);
    }
    const auto minimal=parse(L"--profile --retry-readback-delayed-4ms --gpu-trace fence --frame-trace");
    CHECK(!minimal.invalid && minimal.profile && minimal.frameTrace && minimal.retryReadbackDelayed4ms);
    CHECK(minimal.gpuTrace==fr::trial::GpuTrace::fence && !minimal.wgcTrace && minimal.sendBufferMib==0);
    // Build 32. The fence arm is accepted in the same positions.
    for (auto s:{L"--profile --send-buffer-mib 256 --retry-readback-delayed-4ms --gpu-trace fence --frame-trace",
                 L"--retry-readback-delayed-4ms --profile --send-buffer-mib 256 --gpu-trace fence --frame-trace",
                 L"--profile --retry-readback-delayed-4ms --send-buffer-mib 256 --gpu-trace fence --frame-trace"}) {
        auto o=parse(s);
        CHECK(!o.invalid && o.profile && o.frameTrace && o.sendBufferMib==256);
        CHECK(o.retryReadbackDelayed4ms && !o.retryReadbackDelayed && !o.retryReadback);
        CHECK(!o.wgcTrace && o.gpuTrace==fr::trial::GpuTrace::fence);
        CHECK(o.mode==fr::trial::Mode::interval8 && o.probe==fr::trial::Probe::off);
    }
    for (auto s:{L"--retry-readback-delayed-4ms --retry-readback-delayed-4ms",
                 L"--retry-readback-delayed-4ms --profile --retry-readback",
                 L"--retry-readback-delayed --profile --retry-readback-delayed-4ms",
                 L"--retry-readback-delayed-4ms --profile --probe-wgc",
                 L"--profile --probe-none --retry-readback-delayed-4ms",
                 L"--profile --retry-readback-delayed-4ms --wgc-trace --gpu-trace baseline --frame-trace",
                 L"--profile --retry-readback-delayed-4ms --wgc-trace --gpu-trace fence --frame-trace",
                 L"--profile --probe-none --retry-readback-delayed-4ms --gpu-trace fence --frame-trace",
                 L"--retry-readback-delayed-4ms --profile --probe-wgc --gpu-trace fence --frame-trace",
                 L"--retry-readback-delayed-4ms --gpu-trace fence --frame-trace",
                 L"--profile --retry-readback-delayed-4ms --gpu-trace fence",
                 L"--profile --gpu-trace fence --retry-readback-delayed-4ms --frame-trace",
                 L"--profile --retry-readback-delayed-4ms --frame-trace --gpu-trace fence",
                 L"--profile --gpu-trace fence --frame-trace --retry-readback-delayed-4ms",
                 L"--profile --retry-readback-delayed-4ms --gpu-trace baseline --gpu-trace fence --frame-trace",
                 L"--profile --retry-readback-delayed-4ms --retry-readback-delayed-4ms --gpu-trace fence --frame-trace",
                 L"--retry-readback --profile --retry-readback-delayed-4ms --gpu-trace fence --frame-trace",
                 L"--profile --retry-readback-delayed --retry-readback-delayed-4ms --gpu-trace fence --frame-trace",
                 L"--retry-readback-delayed-4ms --frame-trace",
                 L"--retry-readback-delayed-4ms=1",L"--retry-readback-delayed-4"}) {
        auto o=parse(s);
        CHECK(o.invalid && !o.retryReadbackDelayed4ms && !o.profile);
    }
}

// AC-080/081. The wait decision with a simulated clock and timer.
template<bool longer>
void delays() {
    using namespace fr::readback;
    static_assert(mode_code(false,false)==0 && mode_code(true,false)==1 && mode_code(true,true)==2);
    static constexpr uint64_t us=1000, miss=5'000'000, far=miss+50'000'000;
    constexpr uint64_t target=longer ? 4'000'000 : 1'000'000;
    constexpr uint64_t remaining=target-300*us;
    auto finished=[](std::size_t pending,bool submitted,bool fresh=false) {
        Pass p;
        p.finish(fresh,pending,submitted,miss);
        return p;
    };
    const auto both=finished(2,true), older=finished(2,false);
    CHECK(both.eligible() && both.missed_at()==miss && !older.eligible());

    uint64_t clock=0, asked=0;
    int waits=0, checks=0;
    auto run=[&](const Pass& p,uint64_t start,uint64_t due,uint64_t sleep,
                 DelayState result=DelayState::waited,int stop_at=0) {
        clock=start; asked=0; waits=checks=0;
        return fr::readback::delay(p,due,[&] { return clock; },[&] { return ++checks==stop_at; },
            [&](uint64_t ns) { ++waits; asked=ns; clock+=sleep; return result; },longer);
    };

    // Only the rest of the interval is requested, once.
    auto d=run(both,miss+300*us,far,remaining+50*us);
    CHECK(d.state==DelayState::waited && waits==1 && asked==remaining && checks==2);
    CHECK(d.waited() && d.requested==remaining && d.begin==miss+300*us);
    CHECK(d.duration()==remaining+50*us && d.oversleep()==50*us);
    d=run(both,miss+300*us,far,remaining-100*us);
    CHECK(waits==1 && d.duration()==remaining-100*us && !d.oversleep());
    d=run(both,miss+target-1,far,1);
    CHECK(d.state==DelayState::waited && asked==1);
    d=run(both,miss+target,far,1);
    CHECK(d.state==DelayState::elapsed && !waits && !d.waited());
    // A clock that reads before the miss never asks for more than the target.
    run(both,miss-10,far,target);
    CHECK(waits==1 && asked==target);

    // Without this tick's submission the retry is immediate.
    d=run(older,miss,far,1);
    CHECK(d.state==DelayState::no_submission && !waits);
    for (const auto& p:{finished(1,true),finished(0,false),finished(2,true,true),Pass{}}) {
        d=run(p,miss,far,1);
        CHECK(d.state==DelayState::none && !waits && !d.waited());
    }

    // The slack boundary is inclusive.
    const uint64_t at=miss+300*us, need=guard_ns+remaining+delay_margin_ns;
    CHECK(run(both,at,at+need,1).state==DelayState::waited && waits==1);
    for (auto due:{at+need-1,at,at-1}) {
        d=run(both,at,due,1);
        CHECK(d.state==DelayState::no_slack && !waits && !d.waited());
    }

    // Failures are reported and never waited for again.
    d=run(both,miss,far,target+1000*us,DelayState::timed_out);
    CHECK(d.state==DelayState::timed_out && waits==1 && d.waited() && d.oversleep()==1000*us);
    d=run(both,miss,far,0,DelayState::failed);
    CHECK(d.state==DelayState::failed && waits==1 && d.waited() && !d.duration() && !d.oversleep());

    // A stop is seen before the wait and after it, also after a failed one.
    for (const auto& p:{both,older}) {
        d=run(p,miss,far,1,DelayState::waited,1);
        CHECK(d.state==DelayState::stopped && !waits && !d.waited());
    }
    for (auto result:{DelayState::waited,DelayState::timed_out,DelayState::failed}) {
        d=run(both,miss,far,target,result,2);
        CHECK(d.state==DelayState::stopped && waits==1 && d.waited());
    }
}

void policy() {
    using namespace fr::readback;
    static_assert(active(true,60) && !active(false,60) && !active(true,59) && !active(true,120));
    static_assert(guard_ns==10'000'000);
    static_assert(has_slack(10,10'000'010) && has_slack(10,10'000'011) && !has_slack(10,10'000'009));
    static_assert(!has_slack(10,10) && !has_slack(11,10));
    static_assert(attempted(Outcome::success) && attempted(Outcome::busy) && attempted(Outcome::error));
    static_assert(!attempted(Outcome::deadline) && !attempted(Outcome::no_prior) &&
                  !attempted(Outcome::fresh) && !attempted(Outcome::unavailable));
}

void capture() {
    using namespace automatic;
    using Ids=std::vector<int>;
    constexpr uint64_t ms=1'000'000;
    const Target a{101,1}, b{102,2};
    Selector live;
    Target focus=a;
    uint64_t ns=0;
    auto select=[&] { return live.update(Scene::Fullscreen,focus,true,ns); };
    Video<Fake> video(std::make_unique<Fake>(),false);
    Ids first;
    Outcome outcome{};
    bool sent=false;
    // Same order as capture_loop: poll, audio, retry, final source check.
    auto tick=[&](uint64_t at,auto audio,uint64_t slack=10'000'000) {
        ns=at*ms;
        Fake::mapped.clear();
        CHECK(video.poll(live,select,ns,false)==Result::Picture);
        first=std::exchange(Fake::mapped,{});
        audio();
        const auto due=ns+16*ms;
        outcome=video.retry_readback(due,ns,[&] { return due-slack; });
        sent=outcome!=Outcome::error && video.matches(live,select);
    };
    auto silent=[] {};
    auto image=[&] { return video.image.empty() ? 0 : int(video.image[0]); };

    // A fresh normal pass never retries.
    Fake::done={1};
    tick(1,silent);
    CHECK(outcome==Outcome::fresh && sent && image()==1 && Fake::mapped.empty());
    // This tick's submission is excluded, even if it finishes during audio.
    tick(17,[] { Fake::done={2}; });
    CHECK(outcome==Outcome::no_prior && sent && image()==1 && Fake::mapped.empty());
    Fake::done.clear();
    tick(34,[] { Fake::done={2,3}; });
    CHECK(first==Ids({3,2}) && Fake::mapped==Ids({2}));
    CHECK(outcome==Outcome::success && sent && image()==2 && video.driver->pending==1);
    // Once only per normal pass.
    CHECK(video.retry_readback(100*ms,ns,[] { return uint64_t{0}; })==Outcome::no_prior);
    CHECK(Fake::mapped==Ids({2}) && image()==2);
    Fake::done.clear();
    // The slack check uses the time after audio. The boundary is inclusive.
    tick(50,[] { Fake::done={3}; },guard_ns-1);
    CHECK(outcome==Outcome::deadline && sent && image()==2 && Fake::mapped.empty());
    CHECK(video.driver->pending==2);
    Fake::done.clear();
    tick(67,silent,guard_ns);
    CHECK(first==Ids({5,4,3}) && Fake::mapped==Ids({4,3}));
    CHECK(outcome==Outcome::busy && sent && image()==2 && video.driver->pending==3);
    // Newest prior slot first. Success drops only what is older.
    tick(84,[] { Fake::done={3,4,6}; });
    CHECK(outcome==Outcome::success && Fake::mapped==Ids({5,4}) && image()==4);
    CHECK(video.driver->pending==2 && Fake::discarded==1);
    Fake::done.clear();
    tick(100,silent);
    tick(117,silent);
    CHECK(video.driver->pending==4);
    // With a full ring nothing is submitted, so all four slots are prior.
    tick(134,silent);
    CHECK(outcome==Outcome::busy && Fake::mapped==Ids({8,7,6,5}) && video.driver->pending==4);
    tick(150,[] { Fake::done={5,8}; });
    CHECK(outcome==Outcome::success && Fake::mapped==Ids({8}) && image()==8);
    CHECK(!video.driver->pending && Fake::discarded==4 && Fake::last_id==8);
    Fake::produce=false;
    tick(167,silent);
    CHECK(outcome==Outcome::no_prior && sent && image()==8 && first.empty() && Fake::mapped.empty());
    Fake::produce=true;
    Fake::done.clear();
    tick(184,silent);

    // An error discards every pixel and holds the app until the usual retry.
    tick(200,[] { Fake::error_id=9; });
    CHECK(outcome==Outcome::error && !sent && !video.driver && video.image.empty());
    CHECK(video.reason=="frame - Map failed (HRESULT 0x887A0005)");
    Fake::error_id=0;
    ns=1199*ms;
    CHECK(video.poll(live,select,ns,false)==Result::Blocked && !video.driver);
    CHECK(video.reason=="frame - Map failed (HRESULT 0x887A0005)");
    Fake::done={11};
    tick(1200,silent);
    CHECK(sent && image()==11 && first==Ids({11}) && video.reason.empty());

    // A source change during audio beats a successful retry.
    Fake::done.clear();
    tick(1217,silent);
    tick(1234,[&] { Fake::done={12}; focus=b; });
    CHECK(outcome==Outcome::success && !sent && !video.driver && video.image.empty());
    Fake::done={12,13,14};
    tick(1250,silent);
    CHECK(sent && first==Ids({14}) && image()==14 && video.opened==b);

    // Desktop capture never retries.
    Fake::done={15};
    auto desktop=[&] { return live.display_only(); };
    CHECK(video.poll(live,desktop,1267*ms,false)==Result::Picture && !video.opened);
    CHECK(video.poll(live,desktop,1284*ms,false)==Result::Picture);
    CHECK(video.poll(live,desktop,1300*ms,false)==Result::Picture);
    Fake::done={16};
    Fake::mapped.clear();
    CHECK(video.retry_readback(1400*ms,1300*ms,[] { return uint64_t{0}; })==Outcome::unavailable);
    CHECK(Fake::mapped.empty() && image()==15);

    // Nor does a source without an image to repeat.
    Fake::done.clear();
    ns=1317*ms;
    CHECK(video.poll(live,select,ns,false)==Result::Pending);
    ns=1334*ms;
    CHECK(video.poll(live,select,ns,false)==Result::Pending && video.driver->pending==2);
    Fake::done={18};
    Fake::mapped.clear();
    CHECK(video.retry_readback(1400*ms,ns,[] { return uint64_t{0}; })==Outcome::unavailable);
    CHECK(Fake::mapped.empty() && video.image.empty());
}

// AC-080/081. The same capture with the wait in front of the retry.
template<bool longer>
void delayed_capture() {
    using namespace automatic;
    using fr::readback::DelayState;
    using Ids=std::vector<int>;
    constexpr uint64_t ms=1'000'000, audio=300'000, rest=(longer ? 4 : 1)*ms-audio;
    constexpr uint64_t margin=fr::readback::delay_margin_ns;
    Target a{101,1};
    Selector live;
    uint64_t ns=0, clock=0;
    Fake::last_id=Fake::error_id=0;
    Fake::produce=true;
    Fake::done.clear();
    auto select=[&] { return live.update(Scene::Fullscreen,a,true,ns); };
    Video<Fake> video(std::make_unique<Fake>(),false);
    fr::readback::Delay delay;
    Outcome outcome{};
    Ids first;
    int waits=0;
    bool stop=false, sent=false;
    // during() runs inside the wait and returns the result of the timer.
    auto tick=[&](uint64_t at,Result expected,auto during,uint64_t sleep=(longer ? 3'700'000 : 700'000),uint64_t slack=16'000'000) {
        ns=Fake::clock=at*ms;
        Fake::mapped.clear();
        waits=0;
        CHECK(video.poll(live,select,ns,false)==expected);
        first=std::exchange(Fake::mapped,{});
        clock=ns+audio;
        const auto due=ns+slack;
        delay=video.delay_readback(due,[&] { return clock; },[&] { return stop; },[&](uint64_t wanted) {
            CHECK(wanted==rest && Fake::mapped.empty());
            ++waits;
            clock+=sleep;
            return during();
        },longer);
        outcome=delay.state==DelayState::stopped ? Outcome::unavailable
                                                 : video.retry_readback(due,ns,[&] { return clock; });
        sent=!stop && outcome!=Outcome::error && expected==Result::Picture && video.matches(live,select);
    };
    auto idle=[] { return DelayState::waited; };
    auto image=[&] { return video.image.empty() ? 0 : int(video.image[0]); };

    // Nothing to repeat yet, although the second tick has older work.
    tick(1,Result::Pending,idle);
    CHECK(delay.state==DelayState::none && !waits);
    tick(17,Result::Pending,idle);
    CHECK(delay.state==DelayState::none && !waits && outcome==Outcome::unavailable);
    Fake::done={1};
    tick(34,Result::Picture,idle);
    CHECK(delay.state==DelayState::none && !waits && outcome==Outcome::fresh && image()==1);

    // Older work finishes during the wait. This tick's own slot stays queued.
    tick(50,Result::Picture,[] { Fake::done={3,4}; return DelayState::waited; });
    CHECK(waits==1 && first==Ids({4,3,2}) && Fake::mapped==Ids({3}));
    CHECK(outcome==Outcome::success && sent && image()==3 && video.driver->pending==1);

    // The retry checks the real time again. Its boundary is inclusive.
    Fake::done.clear();
    constexpr uint64_t least=audio+rest+margin+guard_ns;
    tick(67,Result::Picture,idle,rest+margin,least);
    CHECK(waits==1 && outcome==Outcome::busy && Fake::mapped==Ids({4}) && sent);
    tick(84,Result::Picture,[] { Fake::done={4,5}; return DelayState::waited; },rest+margin+1,least);
    CHECK(waits==1 && outcome==Outcome::deadline && Fake::mapped.empty() && sent && image()==3);
    CHECK(video.driver->pending==3);

    // Without a submission the older work is checked at once.
    Fake::done.clear();
    Fake::produce=false;
    tick(100,Result::Picture,idle);
    CHECK(delay.state==DelayState::no_submission && !waits);
    CHECK(outcome==Outcome::busy && Fake::mapped==Ids({6,5,4}));
    Fake::produce=true;

    // A stop during the wait maps and sends nothing.
    tick(117,Result::Picture,[&] { stop=true; Fake::done={4,5,6}; return DelayState::waited; });
    CHECK(delay.state==DelayState::stopped && waits==1 && !sent);
    CHECK(Fake::mapped.empty() && image()==3 && video.driver->pending==4);
    stop=false;

    // No older work, no wait.
    Fake::done={7};
    tick(134,Result::Picture,idle);
    CHECK(outcome==Outcome::fresh && image()==7 && !video.driver->pending);
    tick(150,Result::Picture,idle);
    CHECK(delay.state==DelayState::none && !waits && outcome==Outcome::no_prior && Fake::mapped.empty());

    // A failed timer falls back to the ordinary retry.
    tick(167,Result::Picture,[] { Fake::done={8}; return DelayState::failed; },0);
    CHECK(delay.state==DelayState::failed && waits==1);
    CHECK(outcome==Outcome::success && Fake::mapped==Ids({8}) && image()==8 && sent);

    // An error after the wait still discards everything.
    tick(184,Result::Picture,[] { Fake::error_id=9; return DelayState::waited; });
    CHECK(waits==1 && outcome==Outcome::error && !sent && !video.driver && video.image.empty());
    CHECK(video.reason=="frame - Map failed (HRESULT 0x887A0005)");
    Fake::error_id=0;
    auto refuse=[&] {
        const auto d=video.delay_readback(UINT64_MAX,[&] { return ns; },[] { return false; },
            [](uint64_t) { CHECK(false); return DelayState::failed; },longer);
        return d.state==DelayState::none;
    };
    CHECK(refuse());

    // Desktop capture never waits, even with older work and a submission.
    Fake::done={11};
    auto desktop=[&] { return live.display_only(); };
    for (uint64_t at:{200,217,234}) {
        ns=Fake::clock=at*ms;
        CHECK(video.poll(live,desktop,ns,false)==Result::Picture && !video.opened);
    }
    CHECK(video.driver->readback_pass().eligible() && refuse());

    // Switching apps while the timer is pending invalidates even a recovered frame.
    Fake::done={14};
    tick(251,Result::Picture,idle);
    Fake::done.clear();
    tick(268,Result::Picture,idle);
    tick(285,Result::Picture,[&] {
        a={102,2};
        Fake::done={15};
        return DelayState::waited;
    });
    CHECK(waits==1 && outcome==Outcome::success && !sent && video.image.empty() && !video.driver);
}

// AC-082. Appended columns only. Both modes count eligible ticks alike.
void delay_recording() {
    using namespace fr::perf;
    using fr::readback::Delay;
    using fr::readback::DelayState;
    using fr::readback::Pass;
    constexpr uint64_t due=20'000;
    Pass both, older;
    both.finish(false,2,true,1000);
    older.finish(false,2,false,1000);
    auto make=[&](bool late,const Pass& pass,const Delay& delay,Outcome outcome,uint64_t at) {
        Bucket b{};
        b.retry.observe(true,late);
        b.retry.note(outcome);
        b.retry.decide(pass,delay,outcome,due,at);
        if (outcome==Outcome::success) b.collected=1;
        return b;
    };
    row_count=0;
    {
        Recorder r({1,3440,1440,60,true,false},0,sink);
        r.record(1,0,Mode::WGC,make(true,both,{DelayState::waited,500,1500,2100},Outcome::success,2100),10);
        r.record(2,1,Mode::WGC,make(true,both,{DelayState::failed,300,1700,1800},Outcome::busy,1800),10);
        r.record(3,2,Mode::WGC,make(true,both,{DelayState::no_slack},Outcome::deadline,19'000),10);
        r.record(4,3,Mode::WGC,make(true,older,{DelayState::no_submission},Outcome::busy,1100),10);
    }
    CHECK(row_count==1);
    const auto& s=rows[0].data.retry;
    CHECK(s.prior_busy==s.eligible+s.delay_count(DelayState::no_submission));
    CHECK(s.eligible==s.eligible_success+s.eligible_busy+s.eligible_deadline+s.eligible_errors);
    CHECK(last(csv_row(rows[0]),added)==",2,3,1,1,1,0,1,4,5000,18000,14000,1000"
        ",1,0,1,1,0,1,2,400,500,2,350,600,2,50,100,0\n");
    // The wait is not part of the timed attempts, and none was timed here.
    CHECK(tail(csv_row(rows[0]))==",1,0,4,1,2,1,0,0,,,0,0\n");

    Row row{};
    CHECK(last(csv_row(row),added)==std::string(27,',')+",0\n");
    row.data.retry.observe(false);
    CHECK(last(csv_row(row),added)==",0"+std::string(26,',')+",0\n");
    row.data=make(false,both,{},Outcome::busy,1200);
    CHECK(last(csv_row(row),added)==",1,1,0,1,0,0,0,1,200,200,18800,18800"+std::string(15,',')+",0\n");
    row.data={};
    row.data.retry.observe(true,true);
    CHECK(last(csv_row(row),added)==",2,0,0,0,0,0,0,0,,,,,0,0,0,0,0,0,0,,,0,,,0,,,0\n");
    Bucket extended{};
    extended.retry.observe(true,true,true);
    row.data={};
    row.data.retry.merge(extended.retry);
    CHECK(last(csv_row(row),added)==",3,0,0,0,0,0,0,0,,,,,0,0,0,0,0,0,0,,,0,,,0,,,0\n");
    // Late decisions clamp to zero slack instead of wrapping.
    row.data=make(false,both,{},Outcome::deadline,due+5);
    CHECK(!row.data.retry.slack_total && !row.data.retry.slack_min);

    const auto header=csv_header();
    CHECK(last(header,added)==",readback_retry_mode,readback_eligible,readback_eligible_success"
        ",readback_eligible_busy,readback_eligible_deadline,readback_eligible_error,readback_eligible_sent"
        ",readback_miss_to_retry_n,readback_miss_to_retry_mean_ns,readback_miss_to_retry_max_ns"
        ",readback_retry_slack_mean_ns,readback_retry_slack_min_ns"
        ",readback_delay_no_submission,readback_delay_elapsed,readback_delay_no_slack"
        ",readback_delay_waited,readback_delay_timeout,readback_delay_failed"
        ",readback_wait_requested_n,readback_wait_requested_mean_ns,readback_wait_requested_max_ns"
        ",readback_wait_n,readback_wait_mean_ns,readback_wait_max_ns"
        ",readback_wait_oversleep_n,readback_wait_oversleep_mean_ns,readback_wait_oversleep_max_ns"
        ",miss_retry_wait\n");

    // Slots lost to the wait use the new column. The eight old ones stay zero.
    Gap gap{};
    gap.last=1;
    gap.counts[static_cast<std::size_t>(Phase::retry_wait)]=2;
    gap.trace[gap.used++]={Phase::retry_wait,2};
    row_count=0;
    {
        Recorder r({1,3440,1440,60,true,false},0,sink);
        r.record(1,2,Mode::WGC,{},10,gap);
    }
    const auto line=csv_row(rows[0]);
    CHECK(row_count==1 && rows[0].missed==2 && last(line,1)==",2\n");
    CHECK(line.find(",9:2,0,0,0,0,0,0,0,0,0,,")!=std::string::npos);
    CHECK(std::count(line.begin(),line.end(),',')==std::count(header.begin(),header.end(),','));
}

void recording() {
    using namespace fr::perf;
    auto make=[](Outcome outcome) {
        Bucket b{};
        b.retry.observe(true);
        b.retry.note(outcome);
        if (outcome==Outcome::fresh || outcome==Outcome::success) b.collected=1;
        else if (outcome!=Outcome::no_prior) b.gpu_wait_ticks=1;
        return b;
    };
    {
        Recorder r({1,3440,1440,60,true,false},0,sink);
        uint64_t n=0;
        for (auto o:{Outcome::fresh,Outcome::no_prior,Outcome::success,Outcome::busy,Outcome::deadline}) {
            auto b=make(o);
            if (o==Outcome::success) { b.retry.time.add(300); b.collected_id=b.sent_id=7; }
            if (o==Outcome::busy) b.retry.time.add(100);
            r.record(n+1,n,Mode::WGC,b,10);
            ++n;
        }
        auto failed=make(Outcome::error);
        failed.retry.time.add(50);
        r.record(n+1,n,Mode::Blocked,failed,0);
        r.record(n+2,n+1,Mode::Blocked,{},0);
    }
    CHECK(row_count==2);
    const auto& wgc=rows[0];
    const auto& s=wgc.data.retry;
    CHECK(wgc.ticks==5 && wgc.fresh==2 && wgc.repeats==3 && !wgc.missed);
    CHECK(wgc.data.collected==2 && wgc.data.collected_id==7 && wgc.data.sent_id==7);
    CHECK(s.prior_busy==s.success+s.busy+s.deadline+s.errors);
    CHECK(wgc.repeats==s.no_prior+s.busy+s.deadline);
    CHECK(wgc.repeat_pending==2 && wgc.repeat_idle==1);
    CHECK(tail(csv_row(wgc))==",1,1,3,1,1,1,0,2,200,300,2,0\n");
    CHECK(tail(csv_row(rows[1]))==",1,0,1,0,0,0,1,1,50,50,,0\n");

    // Blank means unknown. Zero is an observed count.
    Row row{};
    CHECK(tail(csv_row(row))==std::string(12,',')+"\n");
    row.data.retry.observe(false);
    CHECK(tail(csv_row(row))==",0"+std::string(11,',')+"\n");
    row.data.retry.observe(true);
    CHECK(tail(csv_row(row))==",1,0,0,0,0,0,0,0,,,,0\n");
    CHECK(tail(csv_header())==",readback_retry_enabled,readback_no_prior,readback_prior_busy"
        ",readback_retry_success,readback_retry_busy,readback_retry_deadline,readback_retry_error"
        ",readback_retry_n,readback_retry_mean_ns,readback_retry_max_ns"
        ",readback_retry_sent_ticks,readback_retry_sent_omitted\n");
    CHECK(csv_header().find(",tcp_video_worst_sender_ms,readback_retry_enabled,")!=std::string::npos);
}

// AC-074. Only retried frames that were actually sent are listed.
void sent_ticks() {
    using namespace fr::perf;
    auto list=[](const Row& row) {
        const auto line=csv_row(row), header=csv_header();
        CHECK(std::count(line.begin(),line.end(),',')==std::count(header.begin(),header.end(),','));
        const auto old=tail(line);
        const auto at=old.rfind(',',old.rfind(',')-1);
        return old.substr(at+1,old.size()-at-2);
    };
    Bucket hit{}, repeat{};
    hit.retry.observe(true);
    hit.retry.note(Outcome::success);
    hit.collected=1;
    repeat.retry.observe(true);
    repeat.retry.note(Outcome::busy);
    row_count=0;
    {
        Recorder r({1,3440,1440,60,true,false},0,sink);
        uint64_t n=0;
        auto record=[&](Mode mode,const Bucket& b,uint64_t bytes) { r.record(n+1,n,mode,b,bytes); ++n; };
        // Ticks 0 to 9 alternate a sent retry with a repeated frame.
        for (int i=0;i<5;++i) { record(Mode::WGC,hit,10); record(Mode::WGC,repeat,10); }
        // Collected, but the final source check failed or the tick was blocked.
        record(Mode::Waiting,hit,0);
        record(Mode::Blocked,hit,0);
        // Ticks 12 to 21. Two more than fit. The list restarts with the row.
        for (int i=0;i<10;++i) record(Mode::WGC,hit,10);
    }
    CHECK(row_count==4);
    CHECK(list(rows[0])=="0|2|4|6|8,0" && rows[0].data.retry.success==5);
    CHECK(list(rows[1])==",0" && rows[1].data.retry.success==1);
    CHECK(list(rows[2])==",0" && rows[2].data.retry.success==1);
    CHECK(list(rows[3])=="12|13|14|15|16|17|18|19,2" && rows[3].data.retry.success==10);

    // Exactly full omits nothing.
    RetrySent full{};
    CHECK(!full.used() && !full.omitted());
    for (uint64_t i=0;i<8;++i) full.add(i);
    CHECK(full.used()==8 && !full.omitted() && full.ticks[7]==7);
    full.add(8);
    CHECK(full.used()==8 && full.omitted()==1 && full.ticks[7]==7);
}
// Only a normal timer wake and a busy retry of one prior job can reach Map.
// Vary the remaining time at the second check independently of the first.
void paired_policy() {
    using namespace fr::readback;
    static_assert(mode_code(true,true,true,true)==4);
    static_assert(mode_code(false,true,true,true)==0);
    constexpr uint64_t due=50'000'000;
    for (bool submitted:{false,true}) for (unsigned prior:{0u,1u,2u,3u})
    for (auto state:{DelayState::none,DelayState::no_submission,DelayState::elapsed,
                     DelayState::no_slack,DelayState::waited,DelayState::timed_out,
                     DelayState::failed,DelayState::stopped})
    for (auto first:{Outcome::unavailable,Outcome::fresh,Outcome::no_prior,Outcome::deadline,
                     Outcome::success,Outcome::busy,Outcome::error})
    for (bool ready:{false,true}) for (bool stop:{false,true})
    for (uint64_t left:{uint64_t{0},guard_ns-1,guard_ns,guard_ns+1}) {
        Pass pass;
        pass.finish(false,prior+unsigned(submitted),submitted,100);
        Delay pause{};
        pause.state=state;
        pause.requested=long_delay_ns; // Even a timeout has a requested wait.
        unsigned calls=0;
        auto r=second_look(pass,pause,first,ready,due,[&]{return due-left;},
                           [&]{return stop;},[&]{++calls; return Outcome::success;});
        const bool allowed=submitted && prior==1 && state==DelayState::waited &&
            first==Outcome::busy && ready && !stop && left>=guard_ns;
        CHECK(calls==unsigned(allowed) && r.attempted()==allowed);
        CHECK(r.merged(first)==(allowed ? Outcome::success : first));
        if (allowed) CHECK(r.checked==due-left && r.begin==r.checked && r.end==r.begin);
        if (prior && !allowed) CHECK(r.skip!=SecondSkip::none);
    }

    // A wrapped ring holds the older slot at index 3, then the new one at 0.
    for (auto result:{Outcome::success,Outcome::busy,Outcome::error}) {
        Pass active;
        active.finish(false,2,true);
        const auto before=active;
        const auto count=active.take();
        CHECK(count==1 && !active.repeatable());
        active.retry_busy(count);
        CHECK(active.repeatable() && !active.take());
        std::size_t oldest=3, pending=2;
        Delay pause{};
        pause.state=DelayState::waited;
        int maps=0;
        const auto action=[&] {
            CHECK(active.take_repeat());
            const bool ok=collect_newest(oldest,pending,1,4,[&](std::size_t slot,std::size_t older) {
                CHECK(slot==3 && older==0);
                ++maps;
                return result==Outcome::success;
            });
            CHECK(ok==(result==Outcome::success));
            return result;
        };
        auto r=second_look(before,pause,Outcome::busy,active.repeatable(),due,
                           []{return uint64_t{100};},[]{return false;},action);
        fr::perf::RetryStats stats;
        stats.observe(true,true,true,true);
        stats.note(r.merged(Outcome::busy));
        stats.decide(before,pause,r.merged(Outcome::busy),due,90);
        CHECK(stats.mode==4 && stats.prior_busy==1 && stats.eligible==1);
        CHECK(stats.success==unsigned(result==Outcome::success) && stats.success==stats.eligible_success);
        CHECK(stats.busy==unsigned(result==Outcome::busy) && stats.busy==stats.eligible_busy);
        CHECK(stats.errors==unsigned(result==Outcome::error) && stats.errors==stats.eligible_errors);
        CHECK(maps==1 && !active.take_repeat() && r.merged(Outcome::busy)==result);
        CHECK(pending==(result==Outcome::success ? 1u : 2u));
        CHECK(oldest==(result==Outcome::success ? 0u : 3u));
        active.begin();
        CHECK(!active.repeatable());
    }
}

// Exercise the real Video error and source checks with the fake driver.
void paired_capture() {
    using namespace fr::readback;
    using namespace automatic;
    const Target original{101,1}, other{102,2};
    for (auto result:{Outcome::success,Outcome::busy,Outcome::error}) {
        Video<Fake> video(std::make_unique<Fake>(),false);
        video.opened=original;
        video.image={5};
        auto& f=*video.driver;
        f.pending=2;
        f.slots={6,7,0,0};
        f.pass.finish(false,2,true);
        const auto before=f.pass;
        Fake::done.clear();
        Fake::mapped.clear();
        Fake::error_id=0;
        constexpr uint64_t due=20'000'000;
        auto clock=[] {return uint64_t{8'000'000};};
        const auto first=video.retry_readback(due,0,clock);
        CHECK(first==Outcome::busy);
        if (result==Outcome::success) Fake::done={6};
        if (result==Outcome::error) Fake::error_id=6;
        Delay pause{};
        pause.state=DelayState::waited;
        auto second=[&] {
            return video.second_readback(before,pause,first,due,0,clock,[]{return false;});
        };
        CHECK(second().outcome==result);
        CHECK(!second().attempted());
        CHECK(Fake::mapped==std::vector<int>({6,6}));
        if (result==Outcome::error) {
            CHECK(!video.driver && video.image.empty() && !video.failure.empty());
        } else {
            CHECK(video.image.front()==(result==Outcome::success ? 6 : 5));
            CHECK(f.pending==(result==Outcome::success ? 1u : 2u));
            CHECK(f.slots[1]==7);
            Selector live;
            auto changed=[&] {return live.update(Scene::Fullscreen,other,true,0);};
            CHECK(!video.matches(live,changed) && !video.driver && video.image.empty());
        }
    }
    Fake::error_id=0;
}
} // namespace

int main() {
    options();
    delayed_options();
    policy();
    four_ms_options();
    paired_options();
    early_ring();
    early_policy();
    early_options();
    paired_policy();
    delays<false>();
    delays<true>();
    capture();
    recording();
    sent_ticks();
    delayed_capture<false>();
    delayed_capture<true>();
    delay_recording();
    paired_capture();
    std::cout << "Readback retry checks passed\n";
}
