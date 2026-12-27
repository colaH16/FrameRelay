// AC-091/092. Only the clock, wait handles, pool and GPU are simulated.
#include "../windows/wgc_trace.hpp"
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)
using namespace fr::perf;

namespace {
std::string drain(WgcQueue& q) {
    std::string s;
    q.finish();
    CHECK(q.drain([&](const std::string& batch) { s+=batch; return true; }));
    return s;
}

struct Window {
    bool registered=true;
    int requests=0, prepares=0;
    void* arrival_event() { ++requests; return registered ? this : nullptr; }
    void prepare_window() { ++prepares; }
};

void waits() {
    constexpr uint64_t due=30'000'000;
    struct Case {
        uint64_t initial,wake;
        bool registered;
        WgcWait result;
        EarlyReason why;
    };
    for (const auto& c : {
        Case{0,0,true,WgcWait::none,EarlyReason::due},
        Case{499'999,0,true,WgcWait::timer,EarlyReason::outside},
        Case{500'000,500'000,true,WgcWait::arrival,EarlyReason::prepare},
        Case{500'001,499'999,true,WgcWait::arrival,EarlyReason::late},
        Case{19'999'999,500'001,true,WgcWait::arrival,EarlyReason::prepare},
        Case{20'000'000,20'000'000,true,WgcWait::arrival,EarlyReason::prepare},
        Case{20'000'001,0,true,WgcWait::timer,EarlyReason::outside},
        Case{5'000'000,0,false,WgcWait::timer,EarlyReason::unregistered},
        Case{5'000'000,0,true,WgcWait::timer,EarlyReason::timer}, // tie
        Case{5'000'000,0,true,WgcWait::arrival,EarlyReason::late},
        Case{5'000'000,0,true,WgcWait::none,EarlyReason::due}, // due before wait
        Case{5'000'000,0,true,WgcWait::failed,EarlyReason::failed}
    }) {
        WgcQueue q;
        auto run=[&](bool trace) {
            Window window{c.registered};
            FrameTick tick;
            std::optional<WgcScope> scope;
            if (trace) scope.emplace(*q.channel(),tick,3);
            int calls=0, watches=0, clocks=0, finishes=0;
            auto wait=[&](uint64_t target,void* event,WgcEvent* row) {
                CHECK(target==due);
                ++calls;
                if (calls==2) CHECK(!event && !row);
                if (c.result==WgcWait::none) return false;
                watches+=event!=nullptr;
                return observe_wait(row,event!=nullptr,[&] {
                    if (c.result==WgcWait::failed) throw std::runtime_error("timer");
                    return event && c.result==WgcWait::arrival;
                });
            };
            try {
                wait_for_tick(&window,due-c.initial,due,[&]{ ++clocks; return due-c.wake; },
                              wait,[&](uint64_t at){ CHECK(at==due-c.wake); ++finishes; });
                CHECK(c.result!=WgcWait::failed);
            } catch (const std::runtime_error&) { CHECK(c.result==WgcWait::failed); }
            CHECK(window.prepares==(c.why==EarlyReason::prepare) && finishes==window.prepares);
            CHECK(clocks==(c.result==WgcWait::arrival));
            CHECK(calls==(c.initial>0)+clocks);
            CHECK(watches==(c.registered && c.initial>=500'000 && c.initial<=20'000'000 &&
                            c.result!=WgcWait::none));
            if (trace) {
                CHECK(wgc_active->watch==watches);
                CHECK(wgc_active->wait_result==cell(c.result));
                CHECK(wgc_active->early_reason==cell(c.why));
            }
            return std::array{calls,watches,clocks,finishes,window.requests,window.prepares};
        };
        const auto off=run(false);
        CHECK(off==run(true));
        CHECK(!wgc_active && drain(q).ends_with("#end\t0\t1\t0\n"));
    }
}

struct Image {
    int id;
    Image(std::nullptr_t) : id(0) {}
    explicit Image(int value) : id(value) {}
    explicit operator bool() const { return id!=0; }
    void Close() { id=0; }
};

FrameTick saved;
void save(const FrameTick& row) noexcept { saved=row; }

// Early hold, replacement, empty poll, repeated image, late prior readback.
// Compare all poll/submit/map/send calls and payload ids across both arms.
std::vector<int> pipeline(bool trace) {
    WgcQueue q;
    FrameSource frames;
    frames.begin();
    fr::capture::Latest<Image> latest;
    std::vector<int> calls;
    int produced=0, pending=0, sent=0;
    uint64_t clock=100;
    for (uint64_t i=0;i<5;++i) {
        FrameScope tick(save,[](FrameTick&) noexcept {});
        tick.row.start(2,60,i,1000);
        std::optional<WgcScope> scope;
        if (trace) scope.emplace(*q.channel(),tick.row,frames.current());
        auto poll=[&](bool early,bool input) {
            frames.begin_drain(early);
            uint64_t count=0,replaced=0;
            observe_drain(early,[&]{ return ++clock; },[&] {
                latest.drain([&] {
                    calls.push_back(early ? 10 : 20);
                    if (!std::exchange(input,false)) return Image(nullptr);
                    frames.dequeued();
                    return Image(++produced);
                },count,replaced);
            });
            frames.end_drain(false);
        };
        if (i<2) poll(true,true);
        tick.row.begin(i,1000,1000);
        frames.enter();
        frames.before(pending!=0);
        poll(false,i==1);
        const auto chosen=latest.take();
        frames.take();
        if (chosen) {
            CHECK(!pending);
            pending=chosen.id;
            calls.push_back(30+pending);
            frames.copied();
            frames.submitted(0);
        }
        if (i==0) CHECK(tick.row.regular.held_before==1 && tick.row.regular.choice==1);
        if (i==1) CHECK(tick.row.regular.replaced==1 && tick.row.regular.choice==3);
        auto collect=[&](bool retry,bool ready) {
            frames.begin_pass(retry);
            if (!pending) return false;
            calls.push_back((retry ? 50 : 40)+pending);
            frames.attempt();
            if (!ready) { frames.busy(); return false; }
            sent=std::exchange(pending,0);
            frames.collected(0,0);
            return true;
        };
        bool fresh=collect(false,i==0);
        fr::readback::Pass pass;
        pass.finish(fresh,pending!=0,bool(chosen));
        frames.end_normal(pending!=0);
        if (pass.take()) {
            fresh=collect(true,i==3);
            frames.end_retry(pending!=0);
        }
        calls.push_back((fresh ? 60 : 70)+sent);
        tick.row.sent(fresh ? FrameOutcome::fresh : FrameOutcome::repeat,cell(i+1));
        CHECK(tick.row.sent_id==sent);
        CHECK(tick.row.submitted==(i<2 ? produced : 0));
        CHECK(tick.row.pending_end==(i==1 || i==2));
        if (trace) {
            CHECK(wgc_active->regular_end_qpc_ns==cell(clock));
            CHECK(wgc_active->regular_begin_qpc_ns==cell(clock-1));
            if (i<2) CHECK(wgc_active->early_end_qpc_ns==cell(clock-2));
            else CHECK(wgc_active->early_begin_qpc_ns==absent);
        }
    }
    CHECK(clock==(trace ? 114 : 100));
    CHECK(drain(q).ends_with(trace ? "#end\t0\t5\t0\n" : "#end\t0\t0\t0\n"));
    return calls;
}

void boundaries() {
    WgcQueue q;
    FrameTick row;
    row.start(3,60,5,100);
    { WgcScope desktop(*q.channel(),row,0); } // No WGC, no sidecar row.
    {
        WgcScope scope(*q.channel(),row,7);
        try {
            observe_drain(true,[]{return 101u;},[]{ throw std::runtime_error("pool"); });
            CHECK(false);
        } catch (const std::runtime_error&) {}
        CHECK(wgc_active->early_begin_qpc_ns==101 && wgc_active->early_end_qpc_ns==absent);
        row.begin(5,100,103);
        row.generation=8;
    }
    WgcObserver old{q.channel(),3,7}, current{q.channel(),3,8};
    int signals=0;
    // Earlier callback is preempted. Its channel and ids cannot follow the
    // next generation. Even shutdown during notification must keep its row.
    old.arrived([]{return 102u;},[&] {
        ++signals;
        current.arrived([]{return 104u;},[&] { ++signals; });
        q.finish();
    });
    old.arrived([]{ CHECK(false); return 105u; },[&] { ++signals; });
    WgcObserver{}.arrived([]{ CHECK(false); return 106u; },[&] { ++signals; });
    CHECK(signals==4);
    const auto out=drain(q);
    CHECK(out.starts_with("1\t0\t2\t3\t8\t5\t\t7\t"));
    CHECK(out.find("2\t0\t1\t3\t8\t\t104\t")!=std::string::npos);
    CHECK(out.find("3\t0\t1\t3\t7\t\t102\t")!=std::string::npos);
    CHECK(out.ends_with("#end\t0\t3\t0\n"));
}
} // namespace

int main() {
    waits();
    const auto baseline=pipeline(false);
    CHECK(baseline==pipeline(true));
    boundaries();
}
