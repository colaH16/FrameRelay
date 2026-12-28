// AC-076..079. Portable checks for the per-tick frame trace. The fake capture
// uses the production candidate, ring, retry and trace code. Only the pool, GPU
// and socket are simulated.
#include "../windows/frame_trace.hpp"
#include "../windows/window_sample.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)
using namespace fr::perf;

namespace {
using Columns=std::map<std::string,std::string>;
std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> result(1);
    for (char c:line) {
        if (c=='\t') result.emplace_back();
        else if (c!='\n') result.back()+=c;
    }
    return result;
}
Columns parse_row(const std::string& line) {
    const auto names=split(frame_header()), values=split(line);
    CHECK(names.size()==values.size() && line.back()=='\n');
    Columns result;
    for (std::size_t i=0;i<names.size();++i) CHECK(result.emplace(names[i],values[i]).second);
    return result;
}

std::vector<FrameTick> rows;
void save(const FrameTick& row) noexcept { rows.push_back(row); }

// Runs one tick through the production guard and returns its only row.
template<class Body>
Columns tick(uint64_t id,Body body) {
    rows.clear();
    auto nothing=[](FrameTick&) noexcept {};
    try {
        FrameScope scope(save,nothing);
        CHECK(frame_active==&scope.row);
        scope.row.start(7,60,id,id*1000);
        body(scope.row);
    } catch (const std::runtime_error&) {}
    CHECK(!frame_active && rows.size()==1);
    return parse_row(frame_line(rows[0]));
}

void options() {
    using namespace fr::trial;
    CHECK(!parse(L"").frameTrace && !parse(L"--profile").frameTrace);
    for (auto s:{L"--profile --frame-trace",L"--profile --wgc-12ms --frame-trace",
                 L"--profile --retry-readback --frame-trace",L"--retry-readback --profile --frame-trace",
                 L"--profile --probe-none --frame-trace",
                 L"--profile --retry-readback-delayed --frame-trace",
                 L"--retry-readback-delayed --profile --frame-trace",
                 L"--profile --send-buffer-mib 256 --retry-readback --frame-trace"}) {
        const auto o=parse(s);
        CHECK(o.frameTrace && o.profile && !o.invalid);
    }
    const auto all=parse(L"--profile --wgc-8ms --send-buffer-mib 256 --retry-readback --frame-trace");
    CHECK(all.sendBufferMib==256 && all.retryReadback && all.mode==fr::trial::Mode::interval8 && all.frameTrace);
    const auto late=parse(L"--profile --send-buffer-mib 256 --retry-readback-delayed --frame-trace");
    CHECK(late.sendBufferMib==256 && late.retryReadbackDelayed && !late.retryReadback && late.frameTrace);
    for (auto s:{L"--frame-trace",L" --frame-trace",L"--frame-trace --profile",L"--self-test --frame-trace",
                 L"--retry-readback --frame-trace",L"--profile --frame-trace --retry-readback",
                 L"--profile --frame-trace --send-buffer-mib 256",L"--profile --frame-trace --frame-trace",
                 L"--profile --frame-trace ",L"--profile  --frame-trace",L"--profile --frame-traces",
                 L"--profile --frame-trace=1",L"--profile--frame-trace",L"--profile --bad --frame-trace",
                 L"--retry-readback-delayed --frame-trace",
                 L"--profile --frame-trace --retry-readback-delayed",
                 L"--profile --retry-readback --retry-readback-delayed --frame-trace",
                 L"--profile --probe-wgc --retry-readback-delayed --frame-trace",
                 L"--profile --probe-wgc --retry-readback --frame-trace"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.frameTrace && !o.profile);
    }
    std::wstring repeated=L"--profile";
    for (int i=0;i<200'000;++i) repeated+=L" --frame-trace";
    CHECK(parse(repeated).invalid);
}

void format() {
    auto empty=parse_row(frame_line(FrameTick{}));
    for (const auto& [name,value]:empty)
        CHECK(value==(name=="row" || name=="lost_before" ? "0" : name=="stage" ? "1" : ""));

    FrameTick t;
    t.start(3,60,10,5000);
    t.begin(12,7000,7100);
    t.regular.notifications=unavailable;
    t.regular.count=0;
    auto c=parse_row(frame_line(t));
    CHECK(c["stream"]=="3" && c["expected_tick"]=="10" && c["tick"]=="12");
    CHECK(c["late_ns"]=="2100" && c["skipped_first"]=="10" && c["skipped"]=="2");
    // Unavailable, measured zero and not applicable stay distinct.
    CHECK(c["tick_notifications"]=="-1" && c["tick_dequeued"]=="0" && c["early_notifications"].empty());
    t.start(3,60,12,7101);
    t.begin(12,7000,7100);
    c=parse_row(frame_line(t));
    CHECK(c["late_ns"]=="-1" && c["skipped"]=="0" && c["skipped_first"].empty());

    // Only what this tick added counts. Unmeasured stages stay blank.
    Bucket b{};
    b.sleep.add(5);
    b.control.add(3);
    const auto before=FrameTimes::of(b);
    b.control.add(7);
    b.map.add(0);
    b.retry.time.add(11);
    b.retry.wait.add(900); // Never part of retry_ns or control_ns.
    t.times=FrameTimes::of(b).since(before);
    c=parse_row(frame_line(t));
    CHECK(c["control_ns"]=="7" && c["map_ns"]=="0" && c["retry_ns"]=="11");
    CHECK(c["timer_wait_ns"].empty() && c["video_send_ns"].empty());
}

// AC-082. New cells follow all earlier ones.
void retry_cells() {
    using fr::readback::Delay;
    using fr::readback::DelayState;
    CHECK(frame_header().ends_with("\tretry_ns\tvideo_send_ns\tretry_mode\tretry_eligible\tretry_delay_state"
        "\tretry_due_ns\tmiss_to_retry_ns\tretry_slack_ns\tretry_wait_requested_ns\tretry_wait_ns"
        "\tretry_wait_oversleep_ns\n"));
    auto cells=[](std::size_t pending,bool submitted,const Delay& delay,uint64_t at) {
        fr::readback::Pass pass;
        pass.finish(false,pending,submitted,1000);
        FrameTick t;
        t.retried(pass,delay,20'000,at);
        return parse_row(frame_line(t));
    };
    FrameTick extended;
    extended.retry_mode=fr::readback::mode_code(true,true,true);
    CHECK(parse_row(frame_line(extended))["retry_mode"]=="3");
    auto c=cells(2,true,{DelayState::waited,500,1500,2100},2100);
    CHECK(c["retry_eligible"]=="1" && c["retry_delay_state"]=="4" && c["retry_due_ns"]=="20000");
    CHECK(c["miss_to_retry_ns"]=="1100" && c["retry_slack_ns"]=="17900");
    CHECK(c["retry_wait_requested_ns"]=="500" && c["retry_wait_ns"]=="600" && c["retry_wait_oversleep_ns"]=="100");
    // Past the next tick. Here -1 is a value.
    c=cells(2,true,{DelayState::timed_out,500,1500,20'001},20'001);
    CHECK(c["retry_delay_state"]=="5" && c["retry_slack_ns"]=="-1");
    // Stopped during the wait, so there was no retry decision.
    c=cells(2,true,{DelayState::stopped,500,1500,2000},0);
    CHECK(c["retry_delay_state"]=="7" && c["retry_wait_ns"]=="500" && c["retry_wait_oversleep_ns"]=="0");
    CHECK(c["miss_to_retry_ns"].empty() && c["retry_slack_ns"].empty());
    // Immediate mode has the same eligibility and no delay cells.
    c=cells(2,true,{},1000);
    CHECK(c["retry_eligible"]=="1" && c["miss_to_retry_ns"]=="0" && c["retry_slack_ns"]=="19000");
    CHECK(c["retry_delay_state"].empty() && c["retry_wait_requested_ns"].empty() && c["retry_wait_ns"].empty());
    CHECK(cells(2,false,{},1000)["retry_eligible"]=="0");
    c=cells(1,true,{},0);
    CHECK(c["retry_eligible"]=="0" && c["retry_due_ns"].empty() && c["miss_to_retry_ns"].empty());
}

// AC-121. The early and regular jobs share a row, never an ID. Verify
// delivery and supersession independently, including a wrapped queue.
void early_cells() {
    fr::readback::paired=true;
    using namespace fr::early;
    Opportunity offer{Skip::none,6,9};
    for (bool newer : {false,true}) {
        FrameSource src;
        src.begin();
        auto c=tick(7,[&](FrameTick& f) {
            f.offered(offer,true);
            src.begin_drain(true); src.dequeued(); src.end_drain(false);
            src.begin_pre(); src.take(); src.stamp(10,1100); src.copied();
            src.submitted(3); src.job(42); src.end_pre();
            f.decided({Skip::none,800,1000,900,1200},12'001'000);
            f.begin(7,12'001'000,12'001'050);
            src.enter(); src.before(1);
            src.begin_drain(false); src.dequeued(); src.end_drain(false);
            src.take(); src.copied(); src.submitted(0);
            src.begin_pass(false); src.attempt();
            if (!newer) { src.busy(); src.attempt(); }
            src.collected(3,newer ? 1 : 0);
            src.end_normal(newer ? 0 : 1);
            f.sent(FrameOutcome::fresh,40);
        });
        CHECK(c.at("pre_enabled")=="1" && c.at("pre_eligible")=="1");
        CHECK(c.at("pre_origin_tick")=="6" && c.at("pre_skip").empty());
        CHECK(c.at("pre_drain_slack_ns")=="12000200" && c.at("pre_copy_slack_ns")=="12000000");
        CHECK(c.at("pre_source_id")=="1" && c.at("pre_source_age_ns")=="100");
        CHECK(c.at("pre_submitted_id")=="1" && c.at("submitted_id")=="2");
        CHECK(c.at("pre_slot")=="3" && c.at("pre_job")=="42");
        CHECK(c.at("sent_id")==(newer ? "2" : "1") && c.at("sent_pre")==(newer ? "0" : "1"));
        CHECK(c.at("pre_discarded_id")==(newer ? "1" : ""));
        CHECK(c.at("pending_end")==(newer ? "0" : "1"));
    }
    auto c=tick(7,[&](FrameTick& f) {
        f.offered(offer,false);
        f.decided({Skip::disabled,900},12'001'000);
    });
    CHECK(c.at("pre_enabled")=="0" && c.at("pre_eligible")=="1");
    CHECK(c.at("pre_copy_slack_ns").empty() && !c.at("pre_skip").empty());
    CHECK(c.at("pre_submitted_id")=="0" && c.at("sent_pre").empty());
    fr::readback::paired=false;
}

void paired_cells() {
    using namespace fr::readback;
    const auto legacy=frame_header();
    CHECK(!paired && legacy.find("second_")==std::string::npos);
    paired=true;
    CHECK(frame_header().starts_with(legacy.substr(0,legacy.size()-1)+"\tsecond_skip\t"));
    FrameSource src;
    src.begin();
    auto c=tick(1,[&](FrameTick& f) {
        src.enter();
        src.before(1);
        src.begin_drain(false); src.dequeued(); src.end_drain(false);
        src.take(); src.copied(); src.submitted(0);
        src.begin_pass(true); src.attempt(); src.busy(); src.end_retry(2);
        src.begin_second(); src.attempt(); src.collected(0,0); src.end_retry(1);
        Second s{};
        s.outcome=Outcome::success;
        s.checked=s.begin=200;
        s.end=220;
        f.looked_again(s,guard_ns+200);
    });
    CHECK(c["retry_result"]=="2" && c["retry_maps"]=="1");
    CHECK(c["pending_end"]=="1" && c["collected_id"]=="1" && c["second_result"]=="4");
    CHECK(c["second_start_qpc_ns"]=="200" && c["second_end_qpc_ns"]=="220");
    CHECK(c["second_slack_ns"]=="10000000" && c["second_skip"].empty());
    c=tick(2,[](FrameTick& f) {
        Second s{};
        s.skip=SecondSkip::no_slack;
        s.checked=222;
        f.looked_again(s,220);
    });
    CHECK(c["second_slack_ns"]=="-2" && c["second_skip"]=="6");
    CHECK(c["second_result"].empty() && c["second_start_qpc_ns"].empty());
    paired=false;
    CHECK(frame_header()==legacy);
}

void outcomes() {
    auto fail=[](FrameStage stage,Cell bytes=absent) {
        return tick(1,[=](FrameTick& row) {
            row.begin(1,1000,1000);
            row.enter(stage);
            row.video_bytes=bytes;
            throw std::runtime_error("exit");
        })["outcome"];
    };
    auto code=[](FrameOutcome o) { return std::to_string(cell(o)); };
    CHECK(fail(FrameStage::checks)==code(FrameOutcome::aborted));
    CHECK(fail(FrameStage::audio)==code(FrameOutcome::aborted));
    CHECK(fail(FrameStage::capture)==code(FrameOutcome::capture_failed));
    CHECK(fail(FrameStage::video_write,0)==code(FrameOutcome::write_failed));
    CHECK(fail(FrameStage::video_write,48)==code(FrameOutcome::partial_write));
    auto c=tick(1,[](FrameTick&) { throw std::runtime_error("timer"); });
    CHECK(c["outcome"]==code(FrameOutcome::aborted) && c["stage"]=="1");
    CHECK(c["tick"].empty() && c["actual_ns"].empty() && c["late_ns"].empty());
    c=tick(1,[](FrameTick& row) { row.end(FrameOutcome::reset); });
    CHECK(c["outcome"]==code(FrameOutcome::reset));
    // A later status failure does not undo a complete video packet.
    c=tick(1,[](FrameTick& row) {
        row.begin(1,1000,1000);
        row.enter(FrameStage::video_write);
        row.video_bytes=100;
        row.sent(FrameOutcome::repeat,42);
        row.enter(FrameStage::report);
        throw std::runtime_error("status");
    });
    CHECK(c["outcome"]==code(FrameOutcome::repeat) && c["sent_ordinal"]=="42" && c["stage"]=="8");
    // Without WGC there is an outcome but no provenance.
    CHECK(c["sent_id"].empty() && c["generation"].empty() && c["image_id"].empty());
    CHECK(tick(1,[](FrameTick& row) { row.sent(FrameOutcome::fresh,unavailable); })["sent_ordinal"]=="-1");

    CHECK(retry_cell(fr::readback::Outcome::fresh)==absent);
    CHECK(retry_cell(fr::readback::Outcome::unavailable)==absent);
    CHECK(retry_cell(fr::readback::Outcome::no_prior)==cell(MapResult::no_eligible));
    CHECK(retry_cell(fr::readback::Outcome::deadline)==cell(MapResult::skipped));
}

struct Image {
    int id=0;
    Image(std::nullptr_t) {}
    explicit Image(int n) : id(n) {}
    void Close() { id=0; }
    explicit operator bool() const { return id!=0; }
};

// Payload numbers come from the pool itself, independent of the trace ids.
struct Fake {
    static constexpr std::size_t capacity=FrameSource::ring;
    fr::capture::Latest<Image> candidate;
    FrameSource frames;
    fr::readback::Pass pass;
    std::array<int,capacity> slots{};
    std::set<int> done;
    std::size_t oldest=0, pending=0;
    int produced=0, source=0, image=0, bad=0;
    bool dirty=false;

    Fake() { frames.begin(); }
    void drain(bool early,int input,bool broken=false) {
        frames.begin_drain(early);
        frames.notifications(cell(uint64_t(input)));
        uint64_t count=0, replaced=0;
        candidate.drain([&] {
            if (!input) {
                if (broken) throw std::runtime_error("pool");
                return Image(nullptr);
            }
            --input;
            frames.dequeued();
            return Image(++produced);
        },count,replaced);
        frames.end_drain(count==8);
    }
    bool collect(std::size_t count) {
        return fr::readback::collect_newest(oldest,pending,count,capacity,
            [&](std::size_t slot,std::size_t older) {
                frames.attempt();
                if (slots[slot]==bad) throw std::runtime_error("map");
                if (!done.contains(slots[slot])) { frames.busy(); return false; }
                image=slots[slot];
                frames.collected(oldest,older);
                return true;
            });
    }
    bool next(int input) {
        pass.begin();
        frames.enter();
        frames.before(pending);
        drain(false,input);
        const auto chosen=candidate.take();
        frames.take();
        if (chosen) {
            source=chosen.id;
            frames.copied();
            dirty=true;
        }
        bool submitted=false;
        if (dirty && pending<capacity) {
            const auto slot=(oldest+pending++)%capacity;
            slots[slot]=source;
            frames.submitted(slot);
            dirty=false;
            submitted=true;
        }
        frames.begin_pass(false);
        const bool fresh=collect(pending);
        pass.finish(fresh,pending,submitted);
        frames.end_normal(pending);
        return fresh;
    }
    bool retry() {
        const auto count=pass.take();
        CHECK(count);
        frames.begin_pass(true);
        const bool found=collect(count);
        frames.end_retry(pending);
        return found;
    }
};

void provenance() {
    auto a=std::make_unique<Fake>();
    uint64_t id=0;
    // An early candidate is replaced by a later one at the tick.
    auto c=tick(++id,[&](FrameTick&) { a->drain(true,2); a->next(1); });
    const auto first_generation=c["generation"];
    CHECK(!first_generation.empty() && first_generation!="0");
    CHECK(c["early_generation"]==first_generation && c["tick_generation"]==first_generation);
    CHECK(c["early_state"]=="1" && c["early_held_before"]=="0" && c["early_first_id"]=="1");
    CHECK(c["early_last_id"]=="2" && c["early_dequeued"]=="2" && c["early_replaced"]=="1");
    CHECK(c["early_choice_id"]=="2" && c["early_notifications"]=="2" && c["early_limit"]=="0");
    CHECK(c["tick_held_before"]=="2" && c["tick_first_id"]=="3" && c["tick_last_id"]=="3");
    CHECK(c["tick_replaced"]=="1" && c["tick_choice_id"]=="3" && c["submitted_id"]=="3");
    CHECK(c["pending_before"]=="0" && c["pending_normal"]=="1" && c["overwritten_id"]=="0");
    CHECK(c["first_result"]=="2" && c["first_maps"]=="1" && c["image_id"]=="0" && c["collected_id"]=="0");
    CHECK(c["retry_result"].empty() && c["selected_state"]=="4" && c["selected_schedule_ns"].empty());

    tick(++id,[&](FrameTick&) { a->next(1); });
    c=tick(++id,[&](FrameTick&) { a->next(2); });
    CHECK(c["submitted_id"]=="6" && c["tick_first_id"]=="5" && c["first_maps"]=="3");
    CHECK(c["early_state"].empty() && c["early_dequeued"].empty());
    tick(++id,[&](FrameTick&) { a->next(1); });
    // Full ring. The source keeps 8, then 9 overwrites it.
    c=tick(++id,[&](FrameTick&) { a->next(1); });
    CHECK(c["pending_before"]=="4" && c["copied"]=="1" && c["submitted_id"]=="0" && c["dirty_after_id"]=="8");
    a->done={3,4,6,7};
    c=tick(++id,[&](FrameTick& row) {
        CHECK(a->next(1));
        row.sent(FrameOutcome::fresh,1);
    });
    CHECK(c["dirty_before_id"]=="8" && c["overwritten_id"]=="8" && c["dirty_after_id"]=="9");
    CHECK(c["first_result"]=="4" && c["first_maps"]=="1" && c["collected_id"]=="7" && c["sent_id"]=="7");
    // Exact ids, not a range. 5 was replaced before submission.
    CHECK(c["discarded"]=="3" && c["discarded_id1"]=="3" && c["discarded_id2"]=="4" && c["discarded_id3"]=="6");
    CHECK(c["pending_normal"]=="0" && a->image==7);
    // A repeat names the earlier frame. An empty pool still submits dirty work.
    c=tick(++id,[&](FrameTick& row) {
        CHECK(!a->next(0));
        row.sent(FrameOutcome::repeat,2);
    });
    CHECK(c["tick_dequeued"]=="0" && c["tick_first_id"].empty() && c["tick_choice_id"]=="0");
    CHECK(c["copied"]=="0" && c["overwritten_id"].empty() && c["selected_state"].empty());
    CHECK(c["submitted_id"]=="9" && c["collected_id"]=="0" && c["sent_id"]=="7" && c["discarded"]=="0");
    // The retry sees only older work and reports separately.
    c=tick(++id,[&](FrameTick& row) {
        CHECK(!a->next(1));
        a->done={9,10};
        CHECK(a->retry());
        row.sent(FrameOutcome::fresh,3);
    });
    CHECK(c["first_result"]=="2" && c["first_maps"]=="2" && c["pending_normal"]=="2");
    CHECK(c["retry_result"]=="4" && c["retry_maps"]=="1" && c["pending_end"]=="1");
    CHECK(c["collected_id"]=="9" && c["sent_id"]=="9" && c["discarded"]=="0" && a->image==9);
    // Collected but rejected by the final source check.
    c=tick(++id,[&](FrameTick& row) {
        CHECK(a->next(0));
        row.invalidated=1;
        row.end(FrameOutcome::waiting);
    });
    CHECK(c["collected_id"]=="10" && c["image_id"]=="10" && c["sent_id"].empty() && c["invalidated"]=="1");
    c=tick(++id,[&](FrameTick&) { a->next(0); });
    CHECK(c["first_result"]=="1" && c["first_maps"]=="0" && c["pending_normal"]=="0");

    // The early drain belongs to the old target, the tick to a new one.
    c=tick(++id,[&](FrameTick&) {
        a->drain(true,9);
        a=std::make_unique<Fake>();
        a->next(1);
    });
    CHECK(c["early_generation"]==first_generation && c["generation"]!=first_generation);
    CHECK(c["tick_generation"]==c["generation"]);
    CHECK(c["early_limit"]=="1" && c["early_dequeued"]=="8" && c["early_first_id"]=="11");
    CHECK(c["early_choice_id"]=="18" && c["tick_held_before"]=="0" && c["tick_choice_id"]=="1");
    CHECK(c["image_id"]=="0" && c["dirty_before_id"]=="0" && c["submitted_id"]=="1");

    // Failures keep the ids seen so far and never look like a zero.
    c=tick(++id,[&](FrameTick& row) {
        row.enter(FrameStage::capture);
        a->drain(false,1,true);
    });
    CHECK(c["tick_state"]=="2" && c["tick_dequeued"]=="1" && c["tick_first_id"]=="2");
    CHECK(c["tick_choice_id"].empty() && c["tick_limit"].empty() && c["outcome"]=="11");
    a=std::make_unique<Fake>();
    a->bad=1;
    c=tick(++id,[&](FrameTick&) { a->next(1); });
    CHECK(c["first_result"]=="5" && c["first_maps"]=="1" && c["pending_normal"].empty());

    // Inactive without begin(), and safe without a bound row.
    FrameSource off;
    c=tick(++id,[&](FrameTick&) {
        off.enter(); off.begin_drain(false); off.dequeued(); off.end_drain(false);
        off.before(1); off.take(); off.copied(); off.submitted(0); off.begin_pass(false);
        off.attempt(); off.collected(0,0); off.end_normal(0);
    });
    CHECK(c["generation"].empty() && c["tick_state"].empty() && c["first_result"].empty());
    a=std::make_unique<Fake>();
    a->next(1);
}

void stamps() {
    auto stamp=[](int64_t raw,uint64_t clock) {
        return tick(1,[=](FrameTick& row) {
            row.begin(1,1000,1000);
            FrameSource s;
            s.begin(); s.begin_drain(false); s.dequeued(); s.end_drain(false); s.take();
            s.stamp(raw,clock);
        });
    };
    auto c=stamp(9,1050);
    CHECK(c["selected_state"]=="1" && c["selected_schedule_ns"]=="-100" && c["selected_age_ns"]=="150");
    c=stamp(10,1000);
    CHECK(c["selected_state"]=="1" && c["selected_schedule_ns"]=="0" && c["selected_age_ns"]=="0");
    c=stamp(12,1150);
    CHECK(c["selected_state"]=="3" && c["selected_schedule_ns"]=="200" && c["selected_age_ns"]=="-50");
    c=stamp(0,1000);
    CHECK(c["selected_state"]=="2" && c["selected_schedule_ns"].empty() && c["selected_age_ns"].empty());
    for (int64_t raw:{int64_t{-1},INT64_MAX})
        CHECK(stamp(raw,1000)["selected_state"]=="4");
}

FrameTick numbered(uint64_t n) {
    FrameTick t;
    t.start(1,60,n,n);
    t.begin(n,n,n);
    return t;
}

void queue() {
    // Overflow leaves a gap in row, unlike a skipped tick.
    FrameQueue<2> q;
    std::string out;
    CHECK(q.push(numbered(0)) && q.push(numbered(1)) && !q.push(numbered(2)));
    bool refill=true;
    CHECK(q.drain([&](const std::string& text) {
        out+=text;
        if (refill) {
            refill=false;
            CHECK(q.push(numbered(3)) && q.push(numbered(4)) && !q.push(numbered(5)));
            q.finish();
        }
        return true;
    }));
    std::istringstream lines(out);
    std::string line;
    struct Expected { const char *row,*lost,*tick; };
    const Expected expected[]{{"1","0","0"},{"2","0","1"},{"4","1","3"},{"5","0","4"}};
    for (const auto& e:expected) {
        CHECK(std::getline(lines,line));
        auto c=parse_row(line+'\n');
        CHECK(c["row"]==e.row && c["lost_before"]==e.lost && c["tick"]==e.tick && c["skipped"]=="0");
    }
    CHECK(std::getline(lines,line) && line=="#end\t0\t4\t2" && !std::getline(lines,line));

    // The limit covers header, rows and footer. Everything after it is counted.
    auto sample=numbered(1);
    sample.row=1;
    const auto size=frame_line(sample).size();
    const uint64_t used=100, limit=used+3*size+frame_footer_reserve;
    for (int less:{0,1}) {
        FrameQueue<8> capped;
        for (int i=0;i<5;++i) CHECK(capped.push(numbered(1)));
        capped.finish();
        out.clear();
        CHECK(capped.drain([&](const std::string& text) { out+=text; return true; },used,limit-less));
        const auto footer=less ? std::string("#end\t1\t2\t3\n") : std::string("#end\t1\t3\t2\n");
        CHECK(out.ends_with(footer) && out.size()==(3-less)*size+footer.size() && used+out.size()<=limit);
    }
    CHECK(std::string("\n#end\t2\t18446744073709551615\t18446744073709551615\n").size()<=frame_footer_reserve);
    static_assert(frame_file_limit==67'108'864);

    // A failed write ends logging, but the footer is still attempted.
    for (bool throws:{false,true}) {
        FrameQueue<4> failed;
        CHECK(failed.push(numbered(1)) && failed.push(numbered(2)));
        failed.finish();
        int writes=0;
        out.clear();
        CHECK(!failed.drain([&](const std::string& text) {
            if (++writes==1) {
                if (throws) throw std::runtime_error("disk");
                return false;
            }
            out+=text;
            return true;
        }));
        CHECK(writes==2 && out=="\n#end\t2\t0\t2\n");
    }
    FrameQueue<1> empty;
    empty.finish();
    CHECK(empty.drain([](const std::string& text) { return text=="#end\t0\t0\t0\n"; }));

    // Concurrent use. Every attempt is either in order in the file or counted.
    auto live=std::make_unique<FrameQueue<64>>();
    out.clear();
    std::thread worker([&] { CHECK(live->drain([&](const std::string& text) { out+=text; return true; })); });
    constexpr uint64_t total=5000;
    for (uint64_t i=1;i<=total;++i) {
        live->push(numbered(i));
        if (i%50==0) std::this_thread::yield();
    }
    live->finish();
    worker.join();
    std::istringstream all(out);
    uint64_t previous=0, written=0;
    while (std::getline(all,line) && line[0]!='#') {
        const auto f=split(line); // row, lost_before, stream, fps, expected_tick
        const auto row=std::stoull(f[0]);
        CHECK(row==previous+1+std::stoull(f[1]) && std::stoull(f[4])==row);
        previous=row;
        ++written;
    }
    CHECK(line=="#end\t0\t"+std::to_string(written)+'\t'+std::to_string(total-written));
}
} // namespace

int main() {
    options();
    format();
    retry_cells();
    outcomes();
    paired_cells();
    early_cells();
    provenance();
    stamps();
    queue();
    std::cout << "Frame trace checks passed\n";
}
