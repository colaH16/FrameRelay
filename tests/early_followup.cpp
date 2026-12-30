// AC-143..149. One follow-up behind a first early submission. The wait, slack
// checks, hand-over, candidate, ring, readback pass and trace are the production
// code. Only the clock, pool, GPU and socket are simulated. The simulation shows
// decisions, not how often they help on a real PC.
#include "../windows/wgc_trace.hpp"
#include "../windows/wgc_trial.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)
using namespace fr::early;
using namespace fr::perf;

namespace {
constexpr uint64_t ms=1'000'000, guard=fr::early::guard_ns;

// AC-143/148/151.
void options() {
    using namespace fr::trial;
    const std::wstring pair=L"--retry-readback-pair-4ms", first=L"--wgc-early-submit";
    const std::wstring next=L"--wgc-early-followup", early=pair+L" "+first, all=early+L" "+next;
    const std::wstring window=L"--early-window-trace", traces=L" --gpu-trace fence --frame-trace";
    CHECK(!fr::early::followup && !parse(L"").wgcEarlyFollowup && !parse(early).wgcEarlyFollowup);
    const auto live=parse(all);
    CHECK(!live.invalid && !live.profile && live.wgcEarlyFollowup && live.wgcEarlySubmit && live.retryReadbackPair4ms);

    // Every position of the first option, with the same result except the flag.
    const std::array<std::pair<std::wstring,std::wstring>,5> places{{
        {L"--profile ",L""},{L"--profile --send-buffer-mib 256 ",L""},{L"--profile --wgc-12ms ",L""},
        {L"--profile ",L" --send-buffer-mib 256"},{L"",L" --profile --send-buffer-mib 256"}}};
    for (const auto& [before,after]:places)
        for (const auto& tail:{std::wstring(),std::wstring(L" --frame-trace"),traces,
                               std::wstring(L" --gpu-trace baseline --frame-trace")}) {
            const auto a=parse(before+early+after+tail), b=parse(before+all+after+tail);
            CHECK(!a.invalid && !b.invalid && !a.wgcEarlyFollowup && b.wgcEarlyFollowup);
            CHECK(a.wgcEarlySubmit && b.wgcEarlySubmit && b.retryReadbackPair4ms && b.profile);
            CHECK(a.mode==b.mode && a.sendBufferMib==b.sendBufferMib && a.frameTrace==b.frameTrace);
            CHECK(a.gpuTrace==b.gpuTrace && !b.wgcTrace && !b.earlyWindowTrace && b.probe==Probe::off);
        }
    const auto full=L"--profile --send-buffer-mib 256 "+all+traces;
    for (const auto& s:{L"--port 42110 "+full,full+L" --port 42110",
                        L"--profile --port 42110 "+all+traces,all+L" --port 42110"}) {
        const auto o=parse(s);
        CHECK(!o.invalid && o.wgcEarlyFollowup && o.portOverride==42110);
    }

    for (const auto& s:{next,L"--profile "+next,L"--profile "+next+traces,first+L" "+next,
            pair+L" "+next,L"--profile "+pair+L" "+next,pair+L" "+next+L" "+first,next+L" "+early,
            all+L" "+next,all+L" "+first,all+L" ",all+L"x",all+L"=1",pair+L" "+first+L"  "+next,
            early+L" --profile "+next,L"--profile "+early+L" --send-buffer-mib 256 "+next,
            L"--profile "+early+traces+L" "+next,L"--profile "+early+L" --gpu-trace fence "+next+L" --frame-trace",
            all+traces,L"--self-test "+all,all+L" --self-test",
            L"--retry-readback "+first+L" "+next,L"--retry-readback-delayed-4ms "+first+L" "+next,
            all+L" --profile --retry-readback",L"--profile --probe-none "+all,L"--profile --probe-wgc "+all,
            L"--profile "+all+L" --wgc-trace --gpu-trace baseline --frame-trace",
            // A port between the options.
            pair+L" --port 42110 "+first+L" "+next,early+L" --port 42110 "+next,
            L"--port 42110 "+next,L"--profile "+early+L" --port 42110 "+next+traces,
            // The early window trace, in any order.
            L"--profile "+all+L" "+window+traces,L"--profile --send-buffer-mib 256 "+all+L" "+window+traces,
            L"--profile "+early+L" "+window+L" "+next+traces,L"--profile "+early+L" "+window+traces+L" "+next,
            L"--profile "+window+L" "+all+traces,window+L" "+all,all+L" "+window,
            all+L" --profile "+window+traces,L"--port 42110 --profile "+all+L" "+window+traces}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.profile && !o.wgcEarlyFollowup && !o.wgcEarlySubmit && !o.earlyWindowTrace && !o.portOverride);
    }
    // The early window trace alone works as before.
    const auto observed=parse(L"--profile "+early+L" "+window+traces);
    CHECK(!observed.invalid && observed.earlyWindowTrace && !observed.wgcEarlyFollowup);
    std::wstring many=L"--profile "+early;
    for (int i=0;i<100'000;++i) many+=L" "+next;
    CHECK(parse(many).invalid && parse(many+traces).invalid);
}

// AC-144/145. All states of the previous tick at every depth.
void policy() {
    // Build 38, written out again so that a change of judge() shows up here.
    const auto legacy=[](const Work& w,bool gap) {
        if (gap) return Skip::gap;
        if (w.early) return Skip::chained;
        if (!w.fresh) return Skip::repeated;
        if (!w.empty || w.copied || w.submitted) return Skip::not_empty;
        return w.dirty || w.pending ? Skip::pending : Skip::none;
    };
    int follows=0;
    for (unsigned mask=0;mask<128;++mask) for (unsigned depth=0;depth<4;++depth) {
        Work w{};
        w.empty=(mask&1)!=0;
        w.copied=(mask&2)!=0;
        w.submitted=(mask&4)!=0;
        w.fresh=(mask&8)!=0;
        w.dirty=(mask&16)!=0;
        w.pending=(mask&32)!=0 ? 1u : 0u;
        w.early=depth;
        const bool gap=(mask&64)!=0, clean=mask==9;
        const auto off=after_send(w,gap,23,8), on=after_send(w,gap,23,8,true);
        CHECK(off.skip==legacy(w,gap) && off.depth==1 && off.follow==Skip::no_send);
        CHECK(off.tick==23 && off.capture==8 && on.tick==23 && on.capture==8);
        const bool follow=depth==1 && clean;
        CHECK(on.eligible()==(off.eligible() || follow) && on.depth==(follow ? 2u : 1u));
        CHECK((on.follow==Skip::none)==follow && (on.follow==Skip::no_send)==(depth==0));
        if (!follow) CHECK(on.skip==off.skip);
        if (depth>1) CHECK(on.follow==Skip::chained && !on.eligible());
        follows+=follow;
    }
    CHECK(follows==1);
}

enum class Fault { none, source, size, copy, submit, regular_poll };
struct Step {
    int early=0;   // Frames that arrive during the wait.
    int regular=0; // Frames that arrive after it.
    bool wake=true;
    uint64_t drained=13*ms, checked=guard+ms/2; // Slack at both checks.
    int stop=0;    // Which question for a stop in this wait gets a yes.
    bool target=true;
    Fault fault=Fault::none;
    bool rebuild=false; // Another capture before this wait.
    bool late=false;    // Wakes one slot late.
    bool sent=true;     // The final check and the write succeed.
};
struct Script {
    std::vector<Step> steps;
    // When a job is finished, by image. 2*t is the normal pass of tick t and
    // 2*t+1 its retry. By default an early job is ready at its tick and a
    // regular one at the next.
    std::map<int,uint64_t> ready;
};

struct Job { uint64_t tick; int id; unsigned depth; bool operator==(const Job&) const = default; };
struct Sent { uint64_t tick; int id; bool fresh; bool operator==(const Sent&) const = default; };
struct Decision { uint64_t tick; Skip skip; unsigned wanted, depth; bool operator==(const Decision&) const = default; };
struct Cost { uint64_t tick; int early, regular, waits; bool operator==(const Cost&) const = default; };
struct Run {
    std::vector<Job> jobs;
    std::vector<Sent> sent;
    std::vector<Decision> decisions; // Eligible attempts only.
    std::vector<Cost> costs;
    int produced=0;
    bool operator==(const Run&) const = default;
};

struct Image {
    int id;
    Image(std::nullptr_t) : id(0) {}
    explicit Image(int value) : id(value) {}
    explicit operator bool() const { return id!=0; }
    void Close() { id=0; }
};

// The same order of steps as windows/capture.cpp.
struct Driver {
    static constexpr std::size_t capacity=FrameSource::ring;
    Run& run;
    const Script& script;
    const uint64_t id;
    const Step* step=nullptr;
    uint64_t tick=0;
    int waiting=0;
    fr::capture::Latest<Image> latest;
    FrameSource frames;
    fr::readback::Pass pass;
    Work work;
    std::array<int,capacity> slots{};
    std::array<uint64_t,capacity> ready{};
    std::size_t oldest=0, pending=0;
    int source=0, image=0;
    unsigned depth=0;
    bool dirty=false, failed=false;

    Driver(Run& r,const Script& s,uint64_t n) : run(r),script(s),id(n) { frames.begin(); }
    void* arrival_event() { return this; }
    uint64_t capture_id() const { return id; }
    bool holds_frame() const { return bool(latest.peek()); }
    unsigned early_depth() const { return depth; }

    void drop() { latest.clear(); frames.clear_held(); }
    void poll(bool early) {
        ++(early ? run.costs.back().early : run.costs.back().regular);
        frames.begin_drain(early);
        if (!early && step->fault==Fault::regular_poll) throw std::runtime_error("pool");
        uint64_t count=0, replaced=0;
        latest.drain([&] {
            if (!waiting) return Image(nullptr);
            --waiting;
            frames.dequeued();
            return Image(++run.produced);
        },count,replaced);
        frames.end_drain(count==8);
    }
    void prepare_window() { if (!failed) poll(true); }
    void submit(unsigned wanted) {
        const auto slot=(oldest+pending)%capacity;
        const auto at=script.ready.find(source);
        slots[slot]=source;
        ready[slot]=at!=script.ready.end() ? at->second : 2*tick+(wanted ? 0u : 2u);
        ++pending;
        frames.submitted(slot);
        run.jobs.push_back({tick,source,wanted});
    }
    Skip submit_early(const Gate& gate) {
        if (failed) return Skip::unavailable;
        if (!holds_frame()) return Skip::no_frame;
        if (pending || dirty) return Skip::pending;
        if (step->fault==Fault::source || step->fault==Fault::size) {
            drop();
            failed=true;
            return step->fault==Fault::source ? Skip::source : Skip::invalid;
        }
        if (const auto skip=gate(); skip!=Skip::none) {
            if (skip!=Skip::late) drop();
            return skip;
        }
        frames.begin_pre();
        source=latest.take().id;
        frames.take();
        frames.copied();
        if (step->fault!=Fault::copy) {
            submit(gate.depth());
            depth=gate.depth();
        }
        frames.end_pre();
        if (step->fault!=Fault::copy && step->fault!=Fault::submit) return Skip::none;
        failed=true;
        return Skip::invalid;
    }
    bool collect(std::size_t count,uint64_t at) {
        return fr::readback::collect_newest(oldest,pending,count,capacity,
            [&](std::size_t slot,std::size_t older) {
                frames.attempt();
                if (ready[slot]>at) { frames.busy(); return false; }
                image=slots[slot];
                frames.collected(oldest,older);
                return true;
            });
    }
    void next() {
        pass.begin();
        work={};
        work.early=std::exchange(depth,0u);
        frames.enter();
        frames.before(pending);
        if (failed) throw std::runtime_error("preparation");
        poll(false);
        const auto chosen=latest.take();
        frames.take();
        if (chosen) {
            source=chosen.id;
            frames.copied();
            dirty=work.copied=true;
        } else work.empty=true;
        if (dirty && pending<capacity) {
            submit(0);
            dirty=false;
            work.submitted=true;
        }
        frames.begin_pass(false);
        work.fresh=collect(pending,2*tick);
        pass.finish(work.fresh,pending,work.submitted);
        frames.end_normal(pending);
        if (const auto count=pass.take()) {
            frames.begin_pass(true);
            work.fresh=collect(count,2*tick+1);
            frames.end_retry(pending);
        }
    }
    Work early_work() const {
        auto result=work;
        result.dirty=dirty;
        result.pending=pending;
        return result;
    }
};

enum class Record { none, rows, saturated };
std::vector<FrameTick> rows;
std::unique_ptr<FrameQueue<1>> full;
void save(const FrameTick& row) noexcept { rows.push_back(row); }
void refuse(const FrameTick& row) noexcept { full->push(row); }
struct Nothing { void operator()(FrameTick&) const noexcept {} };

// The sender loop of windows/server.cpp around one video tick.
Run simulate(const Script& script,bool follow,Record record=Record::rows) {
    fr::early::followup=follow; // Selects the columns, as for a whole process.
    rows.clear();
    full=std::make_unique<FrameQueue<1>>();
    Run run;
    uint64_t captures=1, tick=0;
    int64_t ordinal=0;
    auto driver=std::make_unique<Driver>(run,script,captures);
    Opportunity opportunity;
    for (const auto& step:script.steps) {
        const auto chance=std::exchange(opportunity,{});
        const uint64_t due=1'000*ms+tick*16*ms;
        run.costs.push_back({tick,0,0,0});
        if (step.rebuild) driver=std::make_unique<Driver>(run,script,++captures);
        driver->step=&step;
        driver->tick=tick;
        driver->waiting+=step.early;
        std::optional<FrameScope<Nothing>> trace;
        if (record!=Record::none) {
            trace.emplace(record==Record::rows ? save : refuse,Nothing{});
            trace->row.start(1,60,tick,due);
            trace->row.offered(chance,true);
        }
        int stops=0;
        wait_for_tick(driver.get(),due-15*ms,due,[&]{ return due-step.drained; },
            [&](uint64_t,void* event,WgcEvent*) { ++run.costs.back().waits; return event && step.wake; },
            [&](uint64_t) {
                if (!trace && !chance.eligible()) return;
                const auto a=attempt(chance,true,*driver,tick,due-step.drained,due,
                    [&]{ return due-step.checked; },[&]{ return ++stops==step.stop; },
                    [&]{ return step.target; });
                CHECK(a.depth==driver->depth && (!a.submitted() || a.depth==chance.depth));
                if (chance.eligible()) run.decisions.push_back({tick,a.skip,chance.depth,a.depth});
                if (trace) trace->row.decided(a,due);
            });
        const auto expected=tick;
        if (step.late) ++tick;
        driver->tick=tick;
        driver->waiting+=step.regular;
        if (trace) trace->row.begin(tick,due,due);
        bool blocked=false;
        try { driver->next(); }
        catch (const std::runtime_error&) { blocked=true; }
        if (blocked) {
            if (trace) trace->row.end(FrameOutcome::blocked);
            trace.reset();
            driver=std::make_unique<Driver>(run,script,++captures);
        } else if (driver->image && step.sent) {
            const bool fresh=driver->work.fresh;
            run.sent.push_back({tick,driver->image,fresh});
            opportunity=after_send(driver->early_work(),tick!=expected,tick,driver->capture_id(),follow);
            if (trace) trace->row.sent(fresh ? FrameOutcome::fresh : FrameOutcome::repeat,++ordinal);
        } else {
            if (trace) trace->row.end(FrameOutcome::waiting);
            trace.reset();
            // A picture that fails the final check takes its capture with it.
            if (driver->image) driver=std::make_unique<Driver>(run,script,++captures);
        }
        ++tick;
    }
    return run;
}

// AC-145/146. Holds for every run, with and without the option.
void limits(const Run& run,bool follow) {
    std::map<uint64_t,std::array<int,3>> ticks; // Jobs by depth.
    std::set<int> used;
    for (const auto& job:run.jobs) {
        CHECK(job.depth<=(follow ? 2u : 1u) && used.insert(job.id).second); // No image twice.
        ++ticks[job.tick][job.depth];
    }
    const auto at=[&](uint64_t tick) {
        const auto found=ticks.find(tick);
        return found==ticks.end() ? std::array<int,3>{} : found->second;
    };
    for (const auto& [tick,jobs]:ticks) {
        CHECK(jobs[0]<=1 && jobs[1]+jobs[2]<=1);
        // A clean tick before the first submission, and nothing but it before the
        // follow-up. So 0, 1 and at most 2.
        if (jobs[1]) CHECK(tick && at(tick-1)==(std::array<int,3>{0,0,0}));
        if (jobs[2]) CHECK(tick>1 && at(tick-1)==(std::array<int,3>{0,1,0}));
    }
    for (const auto& cost:run.costs) CHECK(cost.early<=1 && cost.regular<=1 && cost.waits<=2);
    int last=0;
    for (const auto& s:run.sent) {
        CHECK(s.fresh ? s.id>last : s.id==last);
        last=s.id;
    }
}
Run checked(const Script& script,bool follow) {
    const auto run=simulate(script,follow);
    limits(run,follow);
    return run;
}

const Sent& sent_at(const Run& run,uint64_t tick) {
    const auto found=std::find_if(run.sent.begin(),run.sent.end(),[&](const Sent& s){ return s.tick==tick; });
    CHECK(found!=run.sent.end());
    return *found;
}
bool sent(const Run& run,uint64_t tick,int id,bool fresh) { return sent_at(run,tick)==Sent{tick,id,fresh}; }
bool job(const Run& run,Job wanted) { return std::find(run.jobs.begin(),run.jobs.end(),wanted)!=run.jobs.end(); }
bool decided(const Run& run,Decision wanted) {
    return std::find(run.decisions.begin(),run.decisions.end(),wanted)!=run.decisions.end();
}
int followups(const Run& run) {
    return static_cast<int>(std::count_if(run.jobs.begin(),run.jobs.end(),[](const Job& j){ return j.depth==2; }));
}

std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> out(1);
    for (char c:line) {
        if (c=='\t') out.emplace_back();
        else if (c!='\n') out.back()+=c;
    }
    return out;
}
// A cell of the last traced run. The rows are in tick order.
std::string cell_of(std::size_t row,const std::string& name) {
    const auto names=split(frame_header()), values=split(frame_line(rows.at(row)));
    CHECK(names.size()==values.size());
    const auto found=std::find(names.begin(),names.end(),name);
    CHECK(found!=names.end());
    return values[static_cast<std::size_t>(found-names.begin())];
}
std::string code(Skip skip) { return std::to_string(static_cast<int>(skip)); }

// Tick 1 is T-1. Tick 2 is T and submits image 2 (A). Tick 3 is T+1, where the
// wait gets image 3 (B).
Script base() {
    Script s;
    s.steps.resize(7);
    s.steps[0].regular=1;
    s.steps[2].early=1;
    s.steps[3].early=1;
    return s;
}

void scenarios() {
    {   // Only B follows. It is sent one tick earlier.
        const auto s=base();
        const auto off=checked(s,false), on=checked(s,true);
        CHECK((off.jobs==std::vector<Job>{{0,1,0},{2,2,1},{3,3,0}}));
        CHECK((on.jobs==std::vector<Job>{{0,1,0},{2,2,1},{3,3,2}}));
        for (const auto* run:{&off,&on}) CHECK(sent(*run,1,1,true) && sent(*run,2,2,true));
        CHECK(sent(off,3,2,false) && sent(off,4,3,true) && sent(on,3,3,true) && sent(on,4,3,false));
        CHECK(off.costs==on.costs); // No further poll or wait.
    }
    {   // C arrives behind B and is sent at the next tick.
        auto s=base();
        s.steps[3].regular=1;
        const auto off=checked(s,false), on=checked(s,true);
        CHECK(!job(off,{3,3,0}) && job(off,{3,4,0}) && sent(off,3,2,false) && sent(off,4,4,true));
        CHECK(job(on,{3,3,2}) && job(on,{3,4,0}) && sent(on,3,3,true) && sent(on,4,4,true));
        CHECK(off.costs==on.costs);
        // C finishes first. The newest result wins and B is dropped.
        s.ready[4]=6;
        const auto faster=checked(s,true);
        CHECK(sent(faster,3,4,true) && cell_of(3,"pre_discarded_id")=="3" && cell_of(3,"sent_pre")=="0");
        // B is late. Both finish by the next tick.
        s.ready.clear();
        s.ready[3]=8;
        const auto slower=checked(s,true);
        CHECK(sent(slower,3,2,false) && sent(slower,4,4,true));
    }
    {   // B alone is late. The existing retry can still find it.
        auto s=base();
        s.ready[3]=7;
        CHECK(sent(checked(s,true),3,3,true));
        s.ready[3]=8;
        const auto on=checked(s,true);
        CHECK(sent(on,3,2,false) && sent(on,4,3,true));
    }
    {   // The slack is gone at the first or only at the second check. B goes to
        // the regular poll as without the option.
        for (auto [drained,left,reason]:{std::tuple{13*ms,guard-1,Skip::late},
                                         std::tuple{11*ms,11*ms,Skip::no_slack}}) {
            auto s=base();
            s.steps[3].drained=drained;
            s.steps[3].checked=left;
            const auto on=checked(s,true);
            CHECK(decided(on,{3,reason,2,0}));
            CHECK(cell_of(3,"follow_eligible")=="1" && cell_of(3,"follow_skip")==code(reason));
            CHECK(cell_of(3,"pre_depth")=="0" && cell_of(3,"pre_submitted_id")=="0");
            const auto off=checked(s,false);
            CHECK(on.jobs==off.jobs && on.sent==off.sent && on.costs==off.costs);
        }
    }
    {   // A later independent first submission is allowed again. Depth 2 never
        // hands over, although the frames keep coming.
        auto s=base();
        s.steps.resize(9);
        s.steps[4].regular=1;
        s.steps[6].early=1;
        s.steps[7].early=1;
        s.steps[8].early=1;
        const auto on=checked(s,true);
        std::vector<unsigned> depths;
        for (const auto& j:on.jobs) if (j.depth) depths.push_back(j.depth);
        CHECK((depths==std::vector<unsigned>{1,2,1,2}));
        CHECK(cell_of(8,"follow_skip")==code(Skip::chained) && cell_of(8,"pre_skip")==code(Skip::chained));
    }
}

// AC-147/151. Both checks need the same slack, inclusive.
void boundaries() {
    for (uint64_t drained:{guard-1,guard,guard+1}) for (uint64_t left:{guard-1,guard,guard+1}) {
        auto s=base();
        s.steps[3].drained=drained;
        s.steps[3].checked=left;
        const auto on=checked(s,true);
        const auto expected=drained<guard ? Skip::no_slack : left<guard ? Skip::late : Skip::none;
        CHECK(decided(on,{3,expected,2,expected==Skip::none ? 2u : 0u}));
        CHECK(job(on,{3,3,expected==Skip::none ? 2u : 0u}));
        CHECK(cell_of(3,"pre_drain_slack_ns")==std::to_string(drained));
        CHECK(cell_of(3,"pre_copy_slack_ns")==(drained<guard ? "" : std::to_string(left)));
    }
}

// AC-144. Nothing but a clean and complete T hands over.
void origins() {
    const auto refused=[](Script s,Skip reason) {
        const auto on=checked(s,true);
        CHECK(!followups(on));
        CHECK(cell_of(3,"follow_eligible")=="0" && cell_of(3,"follow_skip")==code(reason));
        CHECK(cell_of(3,"follow_first_tick").empty() && cell_of(3,"pre_depth")=="0");
        return on;
    };
    auto s=base();
    s.steps[2].regular=1; // T's own poll found a frame.
    refused(s,Skip::not_empty);
    s=base();
    s.ready[2]=6;         // A is not finished at T.
    refused(s,Skip::repeated);
    s.ready[2]=5;         // The retry of T finds it.
    CHECK(followups(checked(s,true))==1);
    s=base();
    s.steps[2].sent=false;
    refused(s,Skip::no_send);
    s=base();
    s.steps[2].late=true; // T was skipped.
    refused(s,Skip::gap);
    s=base();
    s.steps[2].fault=Fault::regular_poll; // A failed poll is not an empty one.
    refused(s,Skip::no_send);
    s=base();
    s.steps[1].regular=1; // No first submission at T, so nothing to follow.
    CHECK(!followups(checked(s,true)) && cell_of(3,"follow_eligible")=="0" && cell_of(3,"follow_skip").empty());
}

// AC-145/147. Whatever ends the attempt, the permission is gone afterwards.
void faults() {
    const auto fails=[](Script s,Skip reason,unsigned depth=0) {
        s.steps[4].early=1;
        s.steps[5].early=1;
        const auto on=checked(s,true);
        CHECK(followups(on)==static_cast<int>(depth/2));
        CHECK(cell_of(3,"follow_eligible")=="1" && cell_of(3,"follow_first_tick")=="2");
        CHECK(cell_of(3,"follow_skip")==code(reason) && cell_of(3,"pre_skip")==code(reason));
        CHECK(cell_of(3,"pre_depth")==std::to_string(depth));
        CHECK(std::none_of(on.jobs.begin(),on.jobs.end(),[](const Job& j){ return j.tick==4 && j.depth; }));
        return on;
    };
    auto s=base();
    s.steps[3].early=0;  // The wait wakes, but the pool is empty.
    fails(s,Skip::no_frame);
    s=base();
    s.steps[3].wake=false;
    fails(s,Skip::no_drain);
    for (int stop:{1,2}) {
        s=base();
        s.steps[3].stop=stop;
        fails(s,Skip::stopped);
    }
    s=base();
    s.steps[3].target=false;
    CHECK(!job(fails(s,Skip::target),{3,3,0})); // Never the image of another target.
    s=base();
    s.steps[3].rebuild=true;
    fails(s,Skip::changed);
    for (auto [fault,reason]:{std::pair{Fault::source,Skip::source},std::pair{Fault::size,Skip::invalid},
                              std::pair{Fault::copy,Skip::invalid}}) {
        s=base();
        s.steps[3].fault=fault;
        const auto on=fails(s,reason);
        CHECK(cell_of(3,"outcome")=="5" && !job(on,{3,3,0}) && cell_of(3,"pre_submitted_id")=="0");
    }
    // It failed after the job was queued. The depth stays known, the image is lost.
    s=base();
    s.steps[3].fault=Fault::submit;
    const auto on=fails(s,Skip::invalid,2);
    CHECK(cell_of(3,"pre_submitted_id")=="3" && cell_of(3,"outcome")=="5");
    CHECK(std::none_of(on.sent.begin(),on.sent.end(),[](const Sent& x){ return x.id==3; }));

    // Work left in the ring or in the source texture, seen at the last moment.
    for (bool ring:{false,true}) {
        Run run;
        const Script none{};
        const Step step{};
        run.costs.push_back(Cost{});
        Driver d(run,none,7);
        d.step=&step;
        d.waiting=1;
        d.poll(true);
        if (ring) d.pending=1;
        else d.dirty=true;
        const Opportunity chance{Skip::none,9,7,2};
        const auto a=attempt(chance,true,d,10,0,20*ms,[]{ return uint64_t{0}; },[]{ return false; },[]{ return true; });
        CHECK(a.skip==Skip::pending && !a.depth && d.holds_frame() && run.jobs.empty());
        // Another tick or capture never reaches the driver.
        for (const auto& other:{Opportunity{Skip::none,8,7,2},Opportunity{Skip::none,9,6,2}})
            CHECK(attempt(other,true,d,10,0,20*ms,[]{ return uint64_t{0}; },[]{ return false; },
                          []{ return true; }).skip==Skip::changed);
    }
}

// AC-149.
void trace() {
    fr::early::followup=false;
    const auto legacy=frame_header();
    CHECK(legacy.ends_with("\timage_pre\tsent_pre\tpre_discarded_id\n"));
    fr::early::followup=true;
    CHECK(frame_header()==legacy.substr(0,legacy.size()-1)+"\tfollow_eligible\tfollow_first_tick\tfollow_skip\tpre_depth\n");
    fr::readback::paired=false; // Every other retry mode ignores the flag.
    const auto plain=frame_header();
    fr::early::followup=false;
    CHECK(plain==frame_header() && plain.find("pre_")==std::string::npos);
    fr::readback::paired=true;

    checked(base(),true);
    CHECK(cell_of(2,"pre_depth")=="1" && cell_of(2,"pre_eligible")=="1" && cell_of(2,"follow_eligible")=="0");
    CHECK(cell_of(2,"follow_skip").empty() && cell_of(2,"follow_first_tick").empty());
    CHECK(cell_of(3,"pre_depth")=="2" && cell_of(3,"follow_eligible")=="1" && cell_of(3,"follow_first_tick")=="2");
    CHECK(cell_of(3,"follow_skip").empty() && cell_of(3,"pre_skip").empty() && cell_of(3,"pre_origin_tick")=="2");
    CHECK(cell_of(3,"pre_submitted_id")=="3" && cell_of(3,"sent_id")=="3" && cell_of(3,"sent_pre")=="1");
    CHECK(cell_of(3,"sent_ordinal")=="3" && cell_of(4,"follow_skip")==code(Skip::chained));
    // The new cells only follow the old ones.
    for (const auto& row:rows) {
        fr::early::followup=true;
        const auto longer=frame_line(row);
        fr::early::followup=false;
        const auto line=frame_line(row);
        CHECK(longer.starts_with(line.substr(0,line.size()-1)+'\t'));
    }
    checked(base(),false);
    CHECK(frame_header()==legacy && cell_of(3,"pre_skip")==code(Skip::chained) && cell_of(3,"pre_eligible")=="0");
    CHECK(cell_of(3,"pre_drain_slack_ns")=="13000000" && cell_of(3,"pre_copy_slack_ns").empty());

    // Without an offer, for example at another frame rate, everything is blank.
    fr::early::followup=true;
    CHECK(frame_line(FrameTick{}).ends_with("\t\t\t\t\n"));
}

// Many fixed pseudo-random inputs. The decisions never depend on the trace.
void sequences() {
    uint64_t state=0x9e3779b97f4a7c15;
    const auto roll=[&](uint64_t n) {
        state^=state<<13; state^=state>>7; state^=state<<17;
        return state%n;
    };
    int follows=0, firsts=0;
    for (int n=0;n<400;++n) {
        Script s;
        for (uint64_t i=0;i<120;++i) {
            Step step;
            step.early=roll(3) ? 1 : static_cast<int>(roll(4));
            step.regular=roll(4) ? 0 : 1;
            step.wake=roll(10)!=0;
            if (!roll(8)) step.checked=guard-1;
            if (!roll(12)) step.drained=step.checked=11*ms;
            if (n%2) {
                step.stop=roll(30) ? 0 : 2;
                step.target=roll(30)!=0;
                step.sent=roll(20)!=0;
                step.late=!roll(25);
                step.rebuild=!roll(40);
                if (!roll(30)) step.fault=static_cast<Fault>(1+roll(5));
            }
            // Pauses give the ring time to empty, so that new chains can start.
            if (i%6==5) step.early=step.regular=0;
            s.steps.push_back(step);
            if (!roll(6)) s.ready[static_cast<int>(1+roll(120))]=2*i+roll(4);
        }
        for (bool follow:{false,true}) {
            const auto run=checked(s,follow);
            CHECK(run==simulate(s,follow,Record::none) && run==simulate(s,follow,Record::saturated));
            if (follow) follows+=followups(run);
            else CHECK(!followups(run));
            firsts+=static_cast<int>(run.jobs.size())-followups(run);
        }
    }
    CHECK(follows>100 && firsts>follows); // The inputs do reach the new path.
}
} // namespace

int main() {
    fr::readback::paired=true; // Before any row is formatted.
    options();
    policy();
    scenarios();
    boundaries();
    origins();
    faults();
    trace();
    sequences();
    std::cout << "Early follow-up checks passed\n";
}
