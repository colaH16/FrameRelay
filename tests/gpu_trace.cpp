// Build 28. Portable checks for the GPU trace. The production job, fence, ring
// and queue code runs here. Only the GPU, the fence and Map are simulated.
#include "../windows/gpu_trace.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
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
    const auto names=split(gpu_header()), values=split(line);
    CHECK(names.size()==values.size() && line.back()=='\n');
    Columns result;
    for (std::size_t i=0;i<names.size();++i) CHECK(result.emplace(names[i],values[i]).second);
    return result;
}
template<class E> std::string code(E e) { return std::to_string(cell(e)); }
std::string text(uint64_t n) { return std::to_string(n); }

std::vector<GpuEvent> events;
void save(const GpuEvent& e) noexcept { events.push_back(e); }
void ignore(const FrameTick&) noexcept {}
std::vector<Columns> take_rows() {
    std::vector<Columns> result;
    for (const auto& e:std::exchange(events,{})) result.push_back(parse_row(gpu_line(e)));
    return result;
}
std::vector<Columns> only(const std::vector<Columns>& rows,GpuKind kind) {
    std::vector<Columns> result;
    std::copy_if(rows.begin(),rows.end(),std::back_inserter(result),
                 [&](const Columns& c) { return c.at("kind")==code(kind); });
    return result;
}

void options() {
    using namespace fr::trial;
    CHECK(gpu_trace==GpuTrace::off && parse(L"").gpuTrace==GpuTrace::off);
    for (auto s:{L"--profile",L"--profile --frame-trace",L"--retry-readback",
                 L"--profile --retry-readback-delayed --frame-trace"}) {
        const auto o=parse(s);
        CHECK(!o.invalid && o.gpuTrace==GpuTrace::off);
    }
    const auto base=parse(L"--profile --gpu-trace baseline --frame-trace");
    CHECK(base.profile && base.frameTrace && !base.invalid && base.gpuTrace==GpuTrace::baseline);
    const auto full=parse(L"--profile --wgc-12ms --send-buffer-mib 256 --retry-readback-delayed"
                          L" --gpu-trace fence --frame-trace");
    CHECK(full.profile && full.frameTrace && !full.invalid && full.gpuTrace==GpuTrace::fence);
    CHECK(full.mode==fr::trial::Mode::interval12 && full.sendBufferMib==256);
    CHECK(full.retryReadbackDelayed && !full.retryReadback);
    CHECK(parse(L"--retry-readback --profile --gpu-trace fence --frame-trace").gpuTrace==GpuTrace::fence);

    for (auto s:{L"--gpu-trace",L"--gpu-trace fence",L"--gpu-trace baseline --frame-trace",
                 L" --gpu-trace fence --frame-trace",
                 L"--profile --gpu-trace fence",L"--profile --gpu-trace baseline",
                 L"--profile --gpu-trace --frame-trace",L"--profile --gpu-trace  --frame-trace",
                 L"--profile --gpu-trace off --frame-trace",L"--profile --gpu-trace Fence --frame-trace",
                 L"--profile --gpu-trace fences --frame-trace",L"--profile --gpu-trace=fence --frame-trace",
                 L"--profile --gpu-trace fence  --frame-trace",L"--profile  --gpu-trace fence --frame-trace",
                 L"--profile--gpu-trace fence --frame-trace",L"--profile --gpu-traces fence --frame-trace",
                 L"--profile --frame-trace --gpu-trace fence",
                 L"--gpu-trace fence --profile --frame-trace",
                 L"--profile --gpu-trace fence --retry-readback --frame-trace",
                 L"--profile --gpu-trace fence --send-buffer-mib 256 --frame-trace",
                 L"--profile --gpu-trace fence --gpu-trace fence --frame-trace",
                 L"--profile --gpu-trace baseline --gpu-trace fence --frame-trace",
                 L"--profile --gpu-trace baseline fence --frame-trace",
                 L"--profile --gpu-trace fence --frame-trace --frame-trace",
                 L"--profile --probe-none --gpu-trace fence --frame-trace",
                 L"--profile --probe-wgc --gpu-trace baseline --frame-trace",
                 L"--retry-readback --gpu-trace fence --frame-trace",
                 L"--self-test --gpu-trace fence --frame-trace"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.profile && !o.frameTrace && o.gpuTrace==GpuTrace::off);
    }
    std::wstring repeated=L"--profile";
    for (int i=0;i<200'000;++i) repeated+=L" --gpu-trace fence";
    CHECK(parse(repeated).invalid && parse(repeated+L" --frame-trace").invalid);
}

void format() {
    CHECK(gpu_header()==
        "row\tlost_before\tkind\tstream\ttick\tgeneration\tjob\tsubmit_tick\tslot\tresult"
        "\tbegin_qpc_ns\tend_qpc_ns\thresult\tcandidate_id\tsource_tick\tprevious_job\tpending"
        "\tsource_copy_qpc_ns\treadback_copy_qpc_ns\tsignal_qpc_ns\tflush_qpc_ns"
        "\tfence_value\tfence_state\tgpu_sample\tpass\tattempt\tfence_batch\tgpu_polls\tgpu_hz"
        "\tgpu_t0\tgpu_t1\tgpu_t2\tgpu_t3\tgpu_t4\tgpu_t5"
        "\tarm\tjobs\tfence_outstanding\tfence_overflow\tfence_failures\tfence_events_abandoned\n");
    for (const auto& [name,value]:parse_row(gpu_line(GpuEvent{})))
        CHECK(value==(name=="row" || name=="lost_before" ? "0" : ""));
    GpuEvent e;
    e.job=unavailable;
    e.slot=0;
    e.hresult=error_cell(static_cast<int32_t>(0x887A0005u));
    auto c=parse_row(gpu_line(e));
    CHECK(c["job"]=="-1" && c["slot"]=="0" && c["hresult"]=="2289696773");
}

// Same order of calls as Capture.
struct Fake {
    static constexpr std::size_t capacity=GpuJobs::ring;
    GpuJobs jobs;
    FrameSource frames;
    FenceRing shared;
    FenceLane lane{shared};
    std::array<int,capacity> ids{};
    std::set<int> done;
    std::size_t oldest=0, pending=0;
    uint64_t clock=1000, signalled=0;
    int made=0, image=0, bad=0;
    bool dirty=false, fenced=false;
    int32_t signal_error=0, notify_error=0;
    std::vector<uint64_t> notified;
    SampleState sample=SampleState::not_due;

    explicit Fake(fr::trial::GpuTrace arm,Cell state=absent) {
        frames.begin();
        fenced=state==cell(FenceState::ready);
        jobs.open(save,arm,frames.current(),state);
    }
    void submit() {
        auto s=jobs.start(++clock);
        s.readback_copy=cell(++clock);
        if (fenced) {
            lane.signal(s,[&](uint64_t v) {
                s.signal=cell(++clock);
                if (signal_error>=0) signalled=v;
                return signal_error;
            });
        }
        s.flush=cell(++clock);
        s.flushed=cell(++clock);
        if (fenced) lane.watch(s,[&](uint64_t v) { notified.push_back(v); return notify_error; });
        const auto slot=(oldest+pending++)%capacity;
        ids[slot]=++made;
        frames.submitted(slot);
        jobs.submitted(s,slot,frames.submitted_id(slot),pending);
        dirty=false;
    }
    bool collect(std::size_t count,bool retry) {
        jobs.begin_pass(retry);
        return fr::readback::collect_newest(oldest,pending,count,capacity,
            [&](std::size_t slot,std::size_t older) {
                const auto begin=++clock;
                const auto end=++clock;
                if (ids[slot]==bad) {
                    jobs.mapped(slot,begin,end,MapOutcome::error,error_cell(-1));
                    throw std::runtime_error("map");
                }
                const bool ok=done.contains(ids[slot]);
                jobs.mapped(slot,begin,end,ok ? MapOutcome::success : MapOutcome::busy);
                if (!ok) return false;
                image=ids[slot];
                jobs.collected(oldest,older);
                return true;
            });
    }
    bool next(bool input) {
        jobs.enter();
        lane.harvest([&](const FenceNote& n) { jobs.fence(n); });
        if (input) {
            frames.begin_drain(false); frames.dequeued(); frames.end_drain(false); frames.take();
            jobs.copying(++clock,sample);
            frames.copied();
            dirty=true;
        }
        if (dirty && pending<capacity) submit();
        return collect(pending,false);
    }
    void close() {
        auto totals=lane.close([&](const FenceNote& n) { jobs.fence(n); });
        jobs.close(oldest,pending,fenced ? &totals : nullptr);
    }
};

template<class Body> std::vector<Columns> tick(uint64_t id,Body body) {
    events.clear();
    {
        auto nothing=[](FrameTick&) noexcept {};
        FrameScope scope(ignore,nothing);
        scope.row.start(7,60,id,id);
        scope.row.begin(id,id,id);
        try { body(); } catch (const std::runtime_error&) {}
    }
    return take_rows();
}

// AC-121. An early job belongs to the expected tick even when the sender
// later wakes up one tick late. The regular job uses the actual tick.
void early_jobs() {
    for (uint64_t actual : {8u,9u}) {
        Fake a(fr::trial::GpuTrace::baseline);
        events.clear();
        {
            auto nothing=[](FrameTick&) noexcept {};
            FrameScope scope(ignore,nothing);
            scope.row.start(7,60,8,1000);
            a.frames.begin_drain(true); a.frames.dequeued(); a.frames.end_drain(false);
            a.frames.begin_pre(); a.frames.take();
            a.jobs.copying(++a.clock,a.sample);
            a.frames.copied(); a.submit(); a.frames.end_pre();
            scope.row.begin(actual,actual*1000,actual*1000);
            CHECK(!a.next(true));
        }
        const auto rows=take_rows();
        auto jobs=only(rows,GpuKind::submit);
        CHECK(jobs.size()==2 && jobs[0]["job"]!=jobs[1]["job"]);
        for (auto key : {"tick","submit_tick","source_tick"}) {
            CHECK(jobs[0].at(key)=="8" && jobs[1].at(key)==text(actual));
        }
        CHECK(jobs[0].at("candidate_id")=="1" && jobs[1].at("candidate_id")=="2");
        auto maps=only(rows,GpuKind::map);
        CHECK(maps.size()==2 && maps[0].at("job")==jobs[1].at("job"));
        CHECK(maps[1].at("job")==jobs[0].at("job") && maps[1].at("submit_tick")=="8");
        a.close();
        take_rows();
    }
}

void paired_maps() {
    Fake a(fr::trial::GpuTrace::fence,cell(FenceState::ready));
    auto prior=tick(1,[&]{ CHECK(!a.next(true)); });
    auto current=tick(2,[&]{
        CHECK(!a.next(true));
        CHECK(!a.collect(1,true));
        a.jobs.begin_second();
        a.jobs.mapped(0,2000,2010,MapOutcome::success);
        a.jobs.collected(0,0);
        a.pending=1;
        a.oldest=1;
    });
    auto maps=only(current,GpuKind::map);
    CHECK(maps.size()==4);
    CHECK(maps[0]["job"]!=prior[0]["job"]);
    for (unsigned i=1;i<=3;++i) {
        CHECK(maps[i]["pass"]==text(i));
        CHECK(maps[i]["job"]==prior[0]["job"] && maps[i]["slot"]=="0");
        CHECK(maps[i]["submit_tick"]=="1" && maps[i]["tick"]=="2");
    }
    CHECK(maps[2]["result"]=="2" && maps[3]["result"]=="1" && maps[3]["attempt"]=="1");
    a.close();
    take_rows();
}

void lifecycle() {
    events.clear();
    Fake a(fr::trial::GpuTrace::baseline);
    auto rows=take_rows();
    CHECK(rows.size()==1 && rows[0]["kind"]=="1" && rows[0]["arm"]=="1");
    CHECK(rows[0]["result"].empty() && rows[0]["stream"].empty() && rows[0]["tick"].empty());
    const auto generation=rows[0]["generation"];
    CHECK(!generation.empty() && generation!="0");

    a.sample=SampleState::sampled;
    rows=tick(1,[&] { a.next(true); });
    CHECK(rows.size()==2);
    auto s=rows[0], m=rows[1];
    const auto first=std::stoull(s["job"]);
    CHECK(first>0 && s["kind"]=="2" && s["stream"]=="7" && s["tick"]=="1" && s["submit_tick"]=="1");
    CHECK(s["generation"]==generation && s["candidate_id"]=="1" && s["source_tick"]=="1");
    CHECK(s["slot"]=="0" && s["previous_job"]=="0" && s["pending"]=="1" && s["gpu_sample"]=="1");
    // CPU order. The baseline arm has no fence cells at all.
    CHECK(std::stoull(s["source_copy_qpc_ns"])<std::stoull(s["begin_qpc_ns"]));
    CHECK(std::stoull(s["begin_qpc_ns"])<std::stoull(s["readback_copy_qpc_ns"]));
    CHECK(std::stoull(s["readback_copy_qpc_ns"])<std::stoull(s["flush_qpc_ns"]));
    CHECK(std::stoull(s["flush_qpc_ns"])<std::stoull(s["end_qpc_ns"]));
    CHECK(s["signal_qpc_ns"].empty() && s["fence_state"].empty() && s["fence_value"].empty());
    CHECK(m["kind"]=="3" && m["job"]==s["job"] && m["slot"]=="0" && m["pass"]=="1" && m["attempt"]=="1");
    CHECK(m["result"]==code(MapOutcome::busy) && m["hresult"].empty());
    CHECK(std::stoull(m["begin_qpc_ns"])<std::stoull(m["end_qpc_ns"]));

    a.sample=SampleState::not_due;
    for (uint64_t i=2;i<=4;++i) {
        rows=tick(i,[&] { a.next(true); });
        CHECK(rows.size()==1+i && rows[0]["job"]==text(first+i-1) && rows[0]["gpu_sample"]=="2");
        // Newest first, one row per Map call.
        for (uint64_t n=1;n<=i;++n)
            CHECK(rows[n]["attempt"]==text(n) && rows[n]["job"]==text(first+i-n) && rows[n]["tick"]==text(i));
    }
    // A full ring takes the copy, but submits nothing.
    a.sample=SampleState::skipped;
    rows=tick(5,[&] { a.next(true); });
    CHECK(only(rows,GpuKind::submit).empty() && only(rows,GpuKind::map).size()==4);
    a.done={1,3};
    rows=tick(6,[&] { CHECK(a.next(false)); });
    CHECK(rows.size()==4 && a.image==3);
    CHECK(rows[0]["job"]==text(first+3) && rows[0]["result"]=="2");
    CHECK(rows[1]["job"]==text(first+2) && rows[1]["result"]=="1");
    // Finished or not, older jobs end here without a Map call.
    for (std::size_t i=2;i<4;++i) {
        CHECK(rows[i]["kind"]=="4" && rows[i]["result"]=="1");
        CHECK(rows[i]["job"]==text(first+i-2) && rows[i]["slot"]==text(i-2));
        CHECK(rows[i]["submit_tick"]==text(i-1) && rows[i]["tick"]=="6");
    }
    // The waiting image is submitted later. Its copy belongs to tick 5 and to
    // no GPU sample. The slot was last used by the first job.
    rows=tick(7,[&] { a.next(false); });
    s=rows[0];
    CHECK(s["kind"]=="2" && s["job"]==text(first+4) && s["candidate_id"]=="5");
    CHECK(s["source_tick"]=="5" && s["submit_tick"]=="7" && s["gpu_sample"]==code(SampleState::no_copy));
    CHECK(s["slot"]=="0" && s["previous_job"]==text(first) && s["pending"]=="2");

    // The retry sees older jobs only and restarts the attempt count.
    rows=tick(8,[&] {
        CHECK(!a.next(true));
        a.done.insert(4);
        CHECK(a.collect(2,true));
    });
    auto maps=only(rows,GpuKind::map);
    CHECK(maps.size()==5 && maps[2]["pass"]=="1" && maps[2]["attempt"]=="3");
    CHECK(maps[3]["pass"]=="2" && maps[3]["attempt"]=="1" && maps[3]["job"]==text(first+4));
    CHECK(maps[4]["pass"]=="2" && maps[4]["attempt"]=="2" && maps[4]["job"]==text(first+3));
    CHECK(maps[4]["result"]=="1" && only(rows,GpuKind::discard).empty());

    // Teardown after the last tick keeps the stream, but has no tick.
    events.clear();
    a.close();
    rows=take_rows();
    CHECK(rows.size()==3 && !a.jobs.active());
    CHECK(rows[0]["kind"]=="4" && rows[0]["result"]=="2" && rows[0]["job"]==text(first+4));
    CHECK(rows[1]["job"]==text(first+5) && rows[1]["tick"].empty() && rows[1]["stream"]=="7");
    CHECK(rows[2]["kind"]=="7" && rows[2]["jobs"]=="6" && rows[2]["fence_outstanding"].empty());
    a.close(); // Only once.
    a.jobs.mapped(0,1,2,MapOutcome::busy);
    CHECK(events.empty());

    // Job ids continue in the next generation. Candidate ids start again.
    Fake b(fr::trial::GpuTrace::baseline);
    b.bad=1;
    rows=tick(9,[&] { b.next(true); });
    CHECK(rows.size()==2 && rows[0]["job"]==text(first+6) && rows[0]["candidate_id"]=="1");
    CHECK(rows[0]["generation"]!=generation && rows[0]["previous_job"]=="0");
    CHECK(rows[1]["result"]=="3" && rows[1]["hresult"]=="4294967295");

    // Without open() nothing is recorded.
    events.clear();
    GpuJobs off;
    off.enter(); off.copying(1,SampleState::sampled); off.begin_pass(false);
    off.submitted({},0,1,1); off.mapped(0,1,2,MapOutcome::success); off.collected(0,3);
    off.fence({}); off.sampled({}); off.close(0,4);
    CHECK(events.empty() && !off.active());
}

void samples() {
    events.clear();
    Fake a(fr::trial::GpuTrace::baseline);
    GpuReading r;
    r.job={42,3};
    r.polls=2;
    r.frequency=10'000'000;
    r.ticks={5,6,7,8,9,10};
    r.state=ReadState::valid;
    auto rows=tick(6,[&] { a.jobs.sampled(r,900); });
    auto c=rows.at(0);
    CHECK(c["kind"]=="6" && c["job"]=="42" && c["submit_tick"]=="3" && c["tick"]=="6");
    CHECK(c["result"]=="1" && c["gpu_polls"]=="2" && c["gpu_hz"]=="10000000" && c["end_qpc_ns"]=="900");
    CHECK(c["gpu_t0"]=="5" && c["gpu_t5"]=="10" && c["begin_qpc_ns"].empty());
    // Raw values stay visible for a rejected sample.
    r.state=ReadState::disjoint;
    r.frequency=0;
    c=tick(6,[&] { a.jobs.sampled(r,900); }).at(0);
    CHECK(c["result"]=="2" && c["gpu_hz"]=="0" && c["gpu_t0"]=="5");
    // Without data there are no zeros that could look like a measurement.
    for (auto state:{ReadState::failed,ReadState::unavailable,ReadState::outstanding}) {
        r.state=state;
        c=tick(6,[&] { a.jobs.sampled(r); }).at(0);
        CHECK(c["result"]==code(state) && c["gpu_hz"].empty() && c["gpu_t0"].empty() && c["end_qpc_ns"].empty());
    }
}

// Runs the observer inline, as if it woke at this moment.
void fences() {
    const auto ready=cell(FenceState::ready);
    events.clear();
    Fake a(fr::trial::GpuTrace::fence,ready);
    auto rows=take_rows();
    CHECK(rows[0]["arm"]=="2" && rows[0]["result"]=="1");

    rows=tick(1,[&] { a.next(true); });
    auto s=rows[0];
    const auto first=std::stoull(s["job"]);
    CHECK(s["fence_state"]=="1" && s["fence_value"]=="1" && a.signalled==1 && a.notified.size()==1);
    CHECK(std::stoull(s["readback_copy_qpc_ns"])<std::stoull(s["signal_qpc_ns"]));
    CHECK(std::stoull(s["signal_qpc_ns"])<std::stoull(s["flush_qpc_ns"]));
    // A wake without progress changes nothing.
    CHECK(!a.shared.observe(0,5000));
    CHECK(a.shared.observe(1,5001)==1 && !a.shared.observe(1,5002));
    rows=tick(2,[&] { a.next(true); });
    auto f=only(rows,GpuKind::fence);
    CHECK(f.size()==1 && f[0]["job"]==text(first) && f[0]["fence_value"]=="1" && f[0]["end_qpc_ns"]=="5001");
    CHECK(f[0]["submit_tick"]=="1" && f[0]["tick"]=="2" && f[0]["fence_batch"]=="1" && f[0]["result"]=="1");
    // Observed is not submitted: the second job has no row yet.
    rows=tick(3,[&] { a.next(true); });
    CHECK(only(rows,GpuKind::fence).empty());

    // Collecting the newest job discards older ones from staging. All of them
    // are still observed, here through one merged wake.
    a.done={3};
    rows=tick(4,[&] { a.next(false); });
    CHECK(only(rows,GpuKind::discard).size()==2 && !a.pending);
    CHECK(a.shared.observe(3,6000)==2);
    rows=tick(5,[&] { a.next(true); });
    f=only(rows,GpuKind::fence);
    CHECK(f.size()==2 && f[0]["job"]==text(first+1) && f[1]["job"]==text(first+2));
    CHECK(f[0]["fence_batch"]=="2" && f[1]["end_qpc_ns"]=="6000");

    // Teardown reports an observed job and an open one, each exactly once.
    tick(6,[&] { a.next(true); });
    a.shared.observe(4,7000);
    events.clear();
    a.close();
    rows=take_rows();
    f=only(rows,GpuKind::fence);
    CHECK(f.size()==2 && f[0]["result"]=="1" && f[0]["end_qpc_ns"]=="7000");
    CHECK(f[1]["result"]=="3" && f[1]["end_qpc_ns"].empty() && f[1]["fence_batch"].empty());
    CHECK(rows.back()["kind"]=="7" && rows.back()["fence_outstanding"]=="1");
    CHECK(rows.back()["fence_overflow"]=="0" && rows.back()["fence_failures"]=="0");
    // A late wake after the close is harmless, and the event becomes safe.
    CHECK(!a.shared.settled(4) && a.shared.settled(5) && a.shared.observe(5,8000)==1);
    CHECK(events.empty());

    // Unsupported at open. Capture and Map rows continue.
    Fake none(fr::trial::GpuTrace::fence,cell(FenceState::unsupported));
    rows=tick(1,[&] { none.next(true); });
    CHECK(rows.size()==2 && rows[0]["fence_state"]=="2" && rows[0]["fence_value"].empty());
    events.clear();
}

void fence_failures() {
    const auto ready=cell(FenceState::ready);
    // A failed Signal. No notification is requested for it or afterwards.
    Fake a(fr::trial::GpuTrace::fence,ready);
    tick(1,[&] { a.next(true); });
    a.signal_error=static_cast<int32_t>(0x887A0005u);
    auto s=only(tick(2,[&] { a.next(true); }),GpuKind::submit).at(0);
    CHECK(s["fence_state"]=="5" && s["hresult"]=="2289696773" && s["fence_value"]=="2");
    CHECK(a.notified.size()==1);
    a.signal_error=0;
    s=only(tick(3,[&] { a.next(true); }),GpuKind::submit).at(0);
    CHECK(s["fence_state"]=="7" && s["fence_value"].empty() && a.signalled==1 && a.pending==3);
    CHECK(s["signal_qpc_ns"].empty() && !s["flush_qpc_ns"].empty()); // No Signal, no time.
    // The earlier job is unaffected, and only its notification is awaited.
    CHECK(a.shared.settled(1) && a.shared.observe(1,9000)==1);
    auto f=only(tick(4,[&] { a.next(false); }),GpuKind::fence);
    CHECK(f.size()==1 && f[0]["result"]=="1");
    events.clear();
    a.close();
    auto rows=take_rows();
    CHECK(only(rows,GpuKind::fence).empty() && rows.back()["fence_failures"]=="1");
    CHECK(rows.back()["fence_outstanding"]=="0" && rows.back()["jobs"]=="3");

    // A failed notification. The value may complete, but the time is unknown.
    Fake b(fr::trial::GpuTrace::fence,ready);
    b.notify_error=-1;
    s=only(tick(1,[&] { b.next(true); }),GpuKind::submit).at(0);
    CHECK(s["fence_state"]=="6" && s["fence_value"]=="1" && b.signalled==1);
    CHECK(!b.shared.settled(0) && b.shared.observe(1,9000)==1);
    CHECK(only(tick(2,[&] { b.next(false); }),GpuKind::fence).empty());

    // A lost device completes everything as removed, never as a measurement.
    Fake c(fr::trial::GpuTrace::fence,ready);
    tick(1,[&] { c.next(true); });
    tick(2,[&] { c.next(true); });
    CHECK(c.shared.settled(FenceRing::removed) && c.shared.observe(FenceRing::removed,9100)==2);
    f=only(tick(3,[&] { c.next(false); }),GpuKind::fence);
    CHECK(f.size()==2 && f[0]["result"]=="2" && f[1]["result"]=="2" && f[1]["end_qpc_ns"]=="9100");

    // The observer died. Its open job ends as unobserved.
    Fake d(fr::trial::GpuTrace::fence,ready);
    tick(1,[&] { d.next(true); });
    d.shared.fail();
    s=only(tick(2,[&] { d.next(true); }),GpuKind::submit).at(0);
    CHECK(s["fence_state"]=="7" && d.signalled==1);
    events.clear();
    d.close();
    rows=take_rows();
    CHECK(rows.back()["fence_outstanding"]=="1" && rows.back()["fence_failures"]=="1");
}

void saturation() {
    FenceRing ring;
    FenceLane lane(ring);
    uint64_t calls=0;
    std::vector<FenceNote> notes;
    auto keep=[&](const FenceNote& n) { notes.push_back(n); };
    auto submit=[&](uint64_t job) {
        GpuSubmission s;
        s.job.id=job;
        lane.signal(s,[&](uint64_t v) { s.signal=1; calls=v; return 0; });
        lane.watch(s,[](uint64_t) { return 0; });
        CHECK((s.signal==absent)==(s.fence_state==cell(FenceState::overflow)));
        return s;
    };
    for (uint64_t i=1;i<=FenceRing::capacity;++i) CHECK(submit(i).fence_state==cell(FenceState::ready));
    // Full. The submission goes on without a fence and takes no value.
    for (uint64_t i=65;i<=67;++i) {
        const auto s=submit(i);
        CHECK(s.fence_state==cell(FenceState::overflow) && s.fence_value==absent && calls==64);
    }
    // Completion alone frees nothing. An entry returns after its harvest.
    CHECK(ring.observe(10,1)==10 && submit(68).fence_state==cell(FenceState::overflow));
    lane.harvest(keep);
    CHECK(notes.size()==10 && notes[9].job.id==10 && notes[9].batch==10);
    const auto s=submit(69);
    CHECK(s.fence_state==cell(FenceState::ready) && s.fence_value==65);
    CHECK(ring.observe(65,2)==55);
    lane.harvest(keep);
    CHECK(notes.size()==65 && notes[64].job.id==69 && notes[64].value==65);
    const auto totals=lane.close(keep);
    CHECK(!totals.outstanding && totals.overflow==4 && !totals.failures && notes.size()==65);
}

void leases() {
    static_assert(FenceBank::capacity==4 && cell(FenceState::capacity)==8);
    FenceBank bank;
    auto any=[](std::size_t) { return true; };
    {
        std::vector<FenceLease> held;
        for (std::size_t i=0;i<4;++i) {
            held.emplace_back(bank,any);
            CHECK(held.back() && held.back().slot()==i && bank.leased()==i+1);
        }
        CHECK(!FenceLease(bank,any) && bank.leased()==4);
        // Only the released slot comes back. Moving neither frees nor doubles.
        held[2]=FenceLease{};
        CHECK(bank.leased()==3);
        FenceLease again(bank,any);
        FenceLease moved(std::move(again));
        CHECK(!again && moved && moved.slot()==2 && bank.leased()==4);
    }
    CHECK(!bank.leased());
    // A slot whose previous thread still runs is passed over and stays free.
    {
        FenceLease lease(bank,[](std::size_t i) { return i==1; });
        CHECK(lease && lease.slot()==1 && bank.leased()==1);
    }
    CHECK(!FenceLease(bank,[](std::size_t) { return false; }) && !bank.leased());
    // Setup failure after the lease was handed on.
    try {
        FenceLease lease(bank,any);
        auto state=std::make_unique<FenceLease>(std::move(lease));
        CHECK(bank.leased()==1);
        throw std::runtime_error("thread");
    } catch (const std::runtime_error&) {}
    CHECK(!bank.leased());

    // Repeated stalls can take the four slots, and nothing beyond them.
    for (std::size_t i=0;i<100;++i) {
        FenceLease lease(bank,any);
        CHECK(bool(lease)==(i<4));
        FenceRing ring;
        CHECK(ring.push(1,{1}));
        ring.arm(1);
        int waits=0;
        CHECK(!retire_fence(ring,[] { return uint64_t{0}; },[&] { return ++waits<3; }) && waits==3);
        lease.quarantine();
        CHECK(!lease && !bank.leased() && bank.quarantined()==(std::min)(i+1,std::size_t{4}));
    }
}

// The wake state of a slot outlives its lease, like the persistent event.
void generations() {
    FenceBank bank;
    auto any=[](std::size_t) { return true; };
    for (int round=0;round<1000;++round) {
        FenceLease lease(bank,any);
        CHECK(lease && lease.slot()==0);
        FenceRing ring;
        FenceLane lane(ring);
        uint64_t fence=0, notes=0;
        GpuSubmission s;
        s.job.id=static_cast<uint64_t>(round)+1;
        lane.signal(s,[](uint64_t) { return 0; });
        lane.watch(s,[](uint64_t) { return 0; });
        // A stale wake of the previous round. Its value was 1, ours is still 0.
        CHECK(!ring.observe(fence,10) && !ring.settled(fence));
        auto note=[&](const FenceNote& n) { ++notes; CHECK(n.job.id==s.job.id && n.observed==20); };
        lane.harvest(note);
        CHECK(!notes);
        fence=1;
        CHECK(ring.observe(fence,20)==1);
        CHECK(!lane.close(note).outstanding && notes==1);
        CHECK(retire_fence(ring,[&] { return fence; },[] { CHECK(false); return false; }));
    }
    // Stale wakes do not count as completion. Completion at the last look does.
    FenceRing ring;
    CHECK(retire_fence(ring,[] { return uint64_t{0}; },[] { return false; })); // Nothing requested.
    CHECK(ring.push(1,{1}));
    ring.arm(1);
    uint64_t value=0;
    int waits=0;
    CHECK(retire_fence(ring,[&] { return value; },[&] { if (++waits==5) value=1; return true; }) && waits==5);
    value=0;
    CHECK(retire_fence(ring,[&] { return value; },[&] { value=1; return false; }));
    CHECK(retire_fence(ring,[] { return FenceRing::removed; },[] { return false; }));

    // Several openers never share a slot or exceed the cap.
    std::array<std::atomic<int>,FenceBank::capacity> users{};
    std::vector<std::thread> threads;
    for (int t=0;t<8;++t) threads.emplace_back([&] {
        for (int i=0;i<5000;++i) {
            FenceLease lease(bank,any);
            if (!lease) { std::this_thread::yield(); continue; }
            CHECK(users[lease.slot()].fetch_add(1)==0);
            CHECK(users[lease.slot()].fetch_sub(1)==1);
        }
    });
    for (auto& thread:threads) thread.join();
    CHECK(!bank.leased() && !bank.quarantined());
}

// A real observer thread. Values can complete at any time after Signal, even
// before the notification is requested, and wakes can merge.
void concurrency() {
    auto ring=std::make_unique<FenceRing>();
    FenceLane lane(*ring);
    std::atomic<uint64_t> fence{0}, wakes{0};
    std::atomic<bool> stop{false};
    std::thread observer([&] {
        for (;;) {
            const auto seen=wakes.load();
            const bool last=stop.load();
            const auto value=fence.load();
            ring->observe(value,value+1);
            if (last) return;
            wakes.wait(seen);
        }
    });
    constexpr uint64_t total=50'000;
    uint64_t expected=0, overflow=0;
    std::vector<uint64_t> accepted;
    std::size_t read=0;
    auto check=[&](const FenceNote& n) {
        CHECK(n.result==FenceResult::observed && n.value==++expected);
        CHECK(n.job.id==accepted.at(read++) && n.batch>=1 && n.batch<=FenceRing::capacity);
        CHECK(n.observed>n.value); // Never before the completion.
    };
    auto wake=[&] { wakes.fetch_add(1); wakes.notify_one(); };
    for (uint64_t i=1;i<=total;++i) {
        lane.harvest(check);
        GpuSubmission s;
        s.job.id=i;
        const bool late=i%3==0;
        lane.signal(s,[&](uint64_t v) { if (!late) fence.store(v); return 0; });
        lane.watch(s,[&](uint64_t v) { fence.store(v); wake(); return 0; });
        if (s.fence_state==cell(FenceState::ready)) accepted.push_back(i);
        else { CHECK(s.fence_state==cell(FenceState::overflow)); ++overflow; std::this_thread::yield(); }
    }
    stop.store(true);
    wake();
    observer.join();
    const auto totals=lane.close(check);
    CHECK(!totals.outstanding && !totals.failures && totals.overflow==overflow);
    CHECK(read==accepted.size() && read+overflow==total);
}

void queue() {
    auto numbered=[](uint64_t n) { GpuEvent e; e.kind=2; e.job=cell(n); return e; };
    GpuQueue<2> full;
    std::string out;
    CHECK(full.push(numbered(1)) && full.push(numbered(2)) && !full.push(numbered(3)));
    bool refill=true;
    CHECK(full.drain([&](const std::string& t) {
        out+=t;
        if (refill) {
            refill=false;
            CHECK(full.push(numbered(4)));
            full.finish();
        }
        return true;
    }));
    CHECK(out.starts_with("1\t0\t2\t") && out.find("\n4\t1\t2\t")!=std::string::npos);
    CHECK(out.ends_with("#end\t0\t3\t1\n"));

    // The limit covers the footer. Later rows are discarded and counted.
    auto sample=numbered(1);
    sample.row=1;
    const auto size=gpu_line(sample).size();
    GpuQueue<8> capped;
    for (int i=0;i<5;++i) CHECK(capped.push(numbered(1)));
    capped.finish();
    out.clear();
    CHECK(capped.drain([&](const std::string& t) { out+=t; return true; },100,100+2*size+frame_footer_reserve));
    CHECK(out.ends_with("#end\t1\t2\t3\n") && out.size()==2*size+std::string("#end\t1\t2\t3\n").size());

    // A failed file ends the log. The producer still never blocks.
    GpuQueue<4> failed;
    CHECK(failed.push(numbered(1)));
    failed.finish();
    int writes=0;
    out.clear();
    CHECK(!failed.drain([&](const std::string& t) {
        if (++writes==1) return false;
        out+=t;
        return true;
    }));
    CHECK(out=="\n#end\t2\t0\t1\n");
}
} // namespace

int main() {
    options();
    format();
    lifecycle();
    paired_maps();
    early_jobs();
    samples();
    fences();
    fence_failures();
    saturation();
    leases();
    generations();
    concurrency();
    queue();
    std::cout << "GPU trace checks passed\n";
}
