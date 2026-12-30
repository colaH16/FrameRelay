// AC-137..140 and AC-142. The production early window recorder, wait and submit
// policy. Only the clock, pool, GPU and wait handles are simulated.
#include "../windows/wgc_trace.hpp"
#include "../windows/wgc_trial.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)
using namespace fr::perf;

namespace {
uint64_t ticks=0;
uint64_t fake_clock() { return ++ticks; }

std::string drain(EarlyWindowQueue& q,uint64_t used=0,uint64_t limit=early_window_file_limit) {
    std::string s;
    q.finish();
    CHECK(q.drain([&](const std::string& batch) { s+=batch; return true; },used,limit));
    return s;
}
std::vector<std::string> split(const std::string& line,char mark) {
    std::vector<std::string> out(1);
    for (char c:line) {
        if (c==mark) out.emplace_back();
        else out.back()+=c;
    }
    return out;
}
// Rows of a complete file as text cells. A blank is "".
struct Table {
    std::vector<std::string> names=split(early_window_header(),'\t');
    std::vector<std::vector<std::string>> rows;
    std::string footer;
    explicit Table(const std::string& text) {
        names.back().pop_back();
        std::istringstream in(text);
        for (std::string line;std::getline(in,line);) {
            if (line.starts_with("#end")) footer=line;
            else rows.push_back(split(line,'\t'));
        }
        for (const auto& r:rows) CHECK(r.size()==names.size());
    }
    std::string at(std::size_t row,const std::string& name) const {
        const auto i=std::find(names.begin(),names.end(),name);
        CHECK(i!=names.end());
        return rows.at(row)[static_cast<std::size_t>(i-names.begin())];
    }
};

void options() {
    using namespace fr::trial;
    const std::wstring trace=L" --early-window-trace --gpu-trace fence --frame-trace";
    const std::wstring early=L"--retry-readback-pair-4ms --wgc-early-submit";
    for (const auto& prefix:{L"--profile --send-buffer-mib 256 "+early,L"--profile "+early,
                             L"--profile "+early+L" --send-buffer-mib 256",
                             early+L" --profile --send-buffer-mib 256"}) {
        const auto off=parse(prefix+L" --gpu-trace fence --frame-trace"), on=parse(prefix+trace);
        CHECK(!off.invalid && !off.earlyWindowTrace && !on.invalid && on.earlyWindowTrace);
        CHECK(on.profile && on.frameTrace && on.gpuTrace==GpuTrace::fence && !on.wgcTrace);
        CHECK(on.wgcEarlySubmit && on.retryReadbackPair4ms && on.probe==Probe::off);
        CHECK(on.mode==off.mode && on.sendBufferMib==off.sendBufferMib);
    }
    const auto full=L"--profile --send-buffer-mib 256 "+early+trace;
    for (const auto& s:{L"--port 42110 "+full,full+L" --port 42110"}) {
        const auto o=parse(s);
        CHECK(!o.invalid && o.earlyWindowTrace && o.portOverride==42110);
    }
    CHECK(!parse(L"").earlyWindowTrace && !parse(L"--profile").earlyWindowTrace);
    const std::wstring flag=L"--early-window-trace";
    for (const auto& s:{flag,L"--profile "+flag,L"--profile"+trace,early+trace,early+L" "+flag,
            L"--profile "+early+L" "+flag,L"--profile "+early+L" "+flag+L" --frame-trace",
            L"--profile "+early+L" "+flag+L" --gpu-trace fence",
            L"--profile "+early+L" "+flag+L" --gpu-trace baseline --frame-trace",
            L"--profile "+early+L" --gpu-trace fence "+flag+L" --frame-trace",
            L"--profile "+early+L" --gpu-trace fence --frame-trace "+flag,
            L"--profile "+flag+L" "+early+L" --gpu-trace fence --frame-trace",
            L"--profile "+early+L" "+flag+trace,
            L"--profile "+early+L" --wgc-trace"+trace,
            L"--profile "+early+L" "+flag+L" --wgc-trace --gpu-trace baseline --frame-trace",
            L"--profile --retry-readback-pair-4ms"+trace,L"--profile --retry-readback"+trace,
            L"--profile --retry-readback-delayed-4ms"+trace,
            L"--profile --probe-wgc "+early+trace,L"--profile --probe-none"+trace,
            L"--self-test "+early+trace,full+L" ",full+L"x",
            L"--profile "+early+L" "+flag+L"=1 --gpu-trace fence --frame-trace",
            L"--profile "+early+L" "+flag+L" --port 42110 --gpu-trace fence --frame-trace"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.profile && !o.earlyWindowTrace && !o.wgcEarlySubmit);
    }
    std::wstring many=L"--profile "+early;
    for (int i=0;i<100'000;++i) many+=L" "+flag;
    CHECK(parse(many+L" --gpu-trace fence --frame-trace").invalid);
}

void format() {
    const auto header=early_window_header();
    CHECK(header.starts_with("row\tlost_before\tstream\tgeneration\tsubmit_tick\tend_reason\tbegin_qpc_ns\t"));
    CHECK(header.ends_with("\tcallback8_qpc_ns\n"));
    EarlyWindowRow row;
    row.row=1;
    row.entered=0;
    row.first_stamp=unavailable;
    Table t(early_window_line(row));
    CHECK(t.at(0,"callbacks")=="0" && t.at(0,"first_stamp_ns")=="-1" && t.at(0,"callback1_qpc_ns").empty());
    CHECK(stamp_cell(0)==0 && stamp_cell(3)==300 && stamp_cell(-1)==unavailable);
    CHECK(stamp_cell(INT64_MAX/100)==INT64_MAX/100*100 && stamp_cell(INT64_MAX/100+1)==unavailable);

    // The widest possible file stays below the byte limit.
    const auto columns=static_cast<uint64_t>(std::count(header.begin(),header.end(),'\t'))+1;
    CHECK(header.size()+early_window_rows*columns*20+frame_footer_reserve<early_window_file_limit);
}

void arrivals() {
    EarlyArrivals a;
    int signals=0;
    auto notify=[&] { ++signals; };
    // Closed. No clock, only the original notification.
    a.arrived([]() -> uint64_t { CHECK(false); return 0; },notify);
    CHECK(signals==1 && !a.close().entered);

    a.open();
    // The time is taken first and stored last.
    a.arrived([]{ return uint64_t{50}; },[&] {
        ++signals;
        a.arrived([]{ return uint64_t{51}; },notify);
    });
    auto r=a.close();
    CHECK(signals==3 && r.entered==2 && r.stored==2 && !r.missing && !r.omitted);
    CHECK(r.times[0]==51 && r.times[1]==50);

    a.open();
    for (uint64_t i=0;i<11;++i) a.arrived([&]{ return 100+i; },notify);
    r=a.close();
    CHECK(r.entered==11 && r.stored==8 && r.omitted==3 && !r.missing && r.times[7]==107);

    // A callback that is still running is missing from its own window and
    // never shows up in a later one, whether that one is empty or full.
    for (int filled:{0,3,8,9}) {
        a.open();
        const auto late=a.enter([]{ return uint64_t{200}; });
        CHECK(late.window && late.at==200);
        r=a.close();
        CHECK(r.entered==1 && r.missing==1 && !r.stored);
        a.record(late);
        a.open();
        for (int i=0;i<filled;++i) a.arrived([]{ return uint64_t{300}; },notify);
        a.record(late);
        r=a.close();
        CHECK(r.entered==static_cast<uint64_t>(filled) && !r.missing);
        CHECK(r.stored==static_cast<std::size_t>((std::min)(filled,8)) && r.omitted==(filled==9 ? 1u : 0u));
        for (std::size_t i=0;i<r.stored;++i) CHECK(r.times[i]==300);
    }
    // The counter saturates instead of touching the window number.
    a.open();
    for (int i=0;i<70'000;++i) a.arrived([]{ return uint64_t{1}; },notify);
    r=a.close();
    CHECK(r.entered==0xffff && r.missing+r.omitted+r.stored>=r.entered && r.missing);
    a.open();
    CHECK(!a.close().entered);
}

// Several callback threads against a sender that opens and closes windows.
// Each stored time must belong to the window it was reported for.
void race() {
    EarlyArrivals a;
    std::atomic<uint64_t> clock{1};
    std::atomic<bool> done{false};
    std::atomic<uint64_t> notified{0};
    std::array<std::thread,3> threads;
    for (auto& t:threads)
        t=std::thread([&] {
            while (!done.load()) {
                a.arrived([&]{ return clock.fetch_add(1); },[&] { notified.fetch_add(1); });
                std::this_thread::yield();
            }
        });
    for (int i=0;i<20'000;++i) {
        const auto before=clock.fetch_add(1);
        a.open();
        if (i%3==0) std::this_thread::yield();
        const auto r=a.close();
        const auto after=clock.fetch_add(1);
        CHECK(r.stored+r.omitted+r.missing>=r.entered); // More only if saturated.
        for (std::size_t n=0;n<r.stored;++n) CHECK(r.times[n]>before && r.times[n]<after);
    }
    done.store(true);
    for (auto& t:threads) t.join();
    CHECK(notified.load()>0);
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

// Same hooks and order as windows/capture.cpp around the production policy.
struct Driver {
    std::vector<int>& calls;
    std::shared_ptr<EarlyArrivals> signal=std::make_shared<EarlyArrivals>();
    FrameSource frames;
    fr::capture::Latest<Image> latest;
    std::vector<std::vector<int>> polls; // Frames per poll, in order. -1 throws.
    std::size_t polled=0;
    std::size_t pending=0;
    int reads=0;
    bool early=false, failed=false, fail_submit=false;
    fr::early::Work work;

    explicit Driver(std::vector<int>& log) : calls(log) { frames.begin(); }
    ~Driver() { if (early_window_active) early_window_active->release(signal.get()); }

    static int64_t raw(const Image& i) { return 1000+i.id; }
    void callback() { signal->arrived(fake_clock,[&] { calls.push_back(1); }); }

    void poll(bool before) {
        auto input=polled<polls.size() ? polls[polled] : std::vector<int>{};
        ++polled;
        std::size_t next=0;
        frames.begin_drain(before);
        EarlyPoll observed(before,frames.current());
        uint64_t count=0,replaced=0;
        observed.begin();
        latest.drain([&] {
            calls.push_back(before ? 10 : 20);
            if (next==input.size()) return Image(nullptr);
            const int id=input[next++];
            if (id<0) throw std::runtime_error("pool");
            observed.replacing(frames.held_id(),[&] { ++reads; return raw(latest.peek()); });
            frames.dequeued();
            observed.dequeued(frames.held_id());
            return Image(id);
        },count,replaced);
        observed.end(frames.held_id(),count==8);
        frames.end_drain(count==8);
    }
    void* arrival_event() { return this; }
    void prepare_window() {
        try { poll(true); } catch (...) { latest.clear(); frames.clear_held(); failed=true; }
    }
    void measure(const Image& i) {
        frames.stamp(raw(i),200'000);
        if (early_window_active) early_window_active->stamped(raw(i));
    }
    uint64_t capture_id() const { return 1; }
    bool holds_frame() const { return bool(latest.peek()); }
    unsigned early_depth() const { return early ? 1 : 0; }
    fr::early::Skip submit_early(fr::early::Gate gate) {
        if (const auto skip=gate(); skip!=fr::early::Skip::none) return skip;
        auto* observed=early_window_active;
        early=true;
        if (observed) observed->begin(signal.get(),frames.current());
        frames.begin_pre();
        const auto image=latest.take();
        frames.take();
        if (observed) observed->taken(frames.selected_id());
        frames.copied();
        measure(image);
        if (fail_submit) {
            if (observed) observed->close(EarlyWindowEnd::submit_failed);
            frames.end_pre();
            failed=true;
            return fr::early::Skip::invalid;
        }
        callback(); // During the submission.
        calls.push_back(30+image.id);
        ++pending;
        frames.submitted(0);
        if (observed) observed->submitted();
        frames.end_pre();
        return fr::early::Skip::none;
    }
    void next() {
        if (failed) throw std::runtime_error("preparation");
        work={};
        work.early=std::exchange(early,false);
        frames.enter();
        frames.before(pending);
        poll(false);
        const auto image=latest.take();
        frames.take();
        auto* observed=early_window_active;
        if (observed) observed->taken(frames.selected_id());
        if (image) measure(image);
        if (observed) observed->settled();
        if (image) {
            frames.copied();
            calls.push_back(40+image.id);
            ++pending;
            frames.submitted(0);
            work.copied=work.submitted=true;
        } else work.empty=true;
        work.fresh=pending!=0;
        if (pending) --pending;
        calls.push_back(work.fresh ? 50 : 51);
    }
};

struct Script {
    std::vector<std::vector<int>> polls;
    bool wake_next=true;     // The wait of the second tick sees an arrival.
    bool late_next=false;    // The second tick starts after its time.
    bool fail_submit=false;
    int stop_after=99;       // Ticks before the stream ends.
    bool replace=false;      // A new capture after the first tick.
};

// Tick 0 offers the opportunity, the wait of tick 1 submits.
std::vector<int> stream(const Script& script,EarlyWindowQueue* queue,int* reads=nullptr) {
    ticks=1000;
    std::vector<int> calls;
    std::optional<Driver> driver;
    driver.emplace(calls);
    driver->polls=script.polls;
    driver->fail_submit=script.fail_submit;
    std::optional<EarlyWindow> observer;
    if (queue) observer.emplace(*queue,&fake_clock);
    fr::early::Opportunity chance{fr::early::Skip::none,0,1};
    static constexpr uint64_t due=100'000'000;
    for (uint64_t tick=1;tick<4;++tick) {
        if (static_cast<int>(tick)>script.stop_after) break;
        if (script.replace && tick==2) {
            auto rest=driver->polls;
            driver.reset();
            driver.emplace(calls);
            driver->polls=rest;
            driver->polled=2;
        }
        const auto offer=std::exchange(chance,{});
        FrameScope trace(save,[](FrameTick&) noexcept {});
        trace.row.start(5,60,tick,due);
        const bool wake=tick==1 || (tick==2 && script.wake_next);
        const bool late=tick==2 && script.late_next;
        auto wait=[&](uint64_t,void* event,WgcEvent* row) {
            calls.push_back(event ? 60 : 61);
            return observe_wait(row,event!=nullptr,[&] { return event && wake; });
        };
        wait_for_tick(&*driver,late ? due : due-15'000'000,due,[&]{ return due-13'000'000; },wait,
            [&](uint64_t) {
                const auto a=fr::early::attempt(offer,true,*driver,tick,due-13'000'000,due,
                    []{ return due-12'500'000; },[]{ return false; },[]{ return true; });
                calls.push_back(100+static_cast<int>(a.skip));
            });
        driver->callback();
        trace.row.begin(tick,due,due);
        try { driver->next(); }
        catch (const std::runtime_error&) {
            calls.push_back(90);
            if (reads) *reads=driver->reads;
            return calls;
        }
        driver->callback();
        chance=fr::early::after_send(driver->work,false,tick,1);
    }
    if (reads) *reads=driver->reads;
    return calls;
}

// AC-142. Identical calls, decisions and counts with and without the trace.
Table compare(const Script& script,int expected_reads) {
    auto q=std::make_unique<EarlyWindowQueue>();
    int off=0, on=0;
    const auto baseline=stream(script,nullptr,&off);
    CHECK(!early_window_active);
    CHECK(baseline==stream(script,q.get(),&on));
    CHECK(!early_window_active && !off && on==expected_reads);
    Table t(drain(*q));
    CHECK(t.rows.size()==1 && t.footer=="#end\t0\t1\t0");
    CHECK(t.at(0,"stream")=="5" && t.at(0,"submit_tick")=="1" && t.at(0,"source_id")=="1");
    return t;
}
uint64_t number(const Table& t,const char* name) { return std::stoull(t.at(0,name)); }

void windows() {
    // Polls in order: early 1, regular 1, early 2, regular 2.
    {   // Empty regular poll. The next early poll gets a frame that stays chosen.
        const auto t=compare({{{1},{},{2},{}}},0);
        CHECK(t.at(0,"end_reason")=="1" && t.at(0,"source_stamp_ns")=="100100");
        CHECK(t.at(0,"t_state")=="1" && t.at(0,"t_dequeued")=="0" && t.at(0,"t_choice_id")=="0");
        CHECK(t.at(0,"t_first_id").empty() && t.at(0,"t_selected_id")=="0");
        CHECK(t.at(0,"t_selected_stamp_ns").empty());
        CHECK(t.at(0,"next_wait_result")=="2" && t.at(0,"next_early_reason")=="7");
        CHECK(t.at(0,"next_early_state")=="1" && t.at(0,"next_early_first_id")=="2");
        CHECK(t.at(0,"next_dequeued")=="0" && t.at(0,"next_choice_id")=="2");
        CHECK(t.at(0,"first_id")=="2" && t.at(0,"first_poll")=="2");
        CHECK(t.at(0,"first_stamp_ns")=="100200" && t.at(0,"first_stamp_from")=="1");
        CHECK(t.at(0,"next_selected_id")=="2" && t.at(0,"next_selected_stamp_ns")=="100200");
        CHECK(t.at(0,"t_tick")=="1" && t.at(0,"next_early_tick")=="2" && t.at(0,"next_tick")=="2");
        // One callback each during the submission, before and after the poll,
        // and one before the last poll.
        CHECK(t.at(0,"callbacks")=="4" && t.at(0,"callbacks_missing")=="0" && t.at(0,"callbacks_omitted")=="0");
        CHECK(number(t,"begin_qpc_ns")<number(t,"callback1_qpc_ns"));
        CHECK(number(t,"callback1_qpc_ns")<number(t,"submit_end_qpc_ns"));
        CHECK(number(t,"submit_end_qpc_ns")<number(t,"callback2_qpc_ns"));
        CHECK(number(t,"callback2_qpc_ns")<number(t,"t_begin_qpc_ns"));
        CHECK(number(t,"t_end_qpc_ns")<number(t,"callback3_qpc_ns"));
        CHECK(number(t,"callback4_qpc_ns")<number(t,"next_begin_qpc_ns"));
        CHECK(t.at(0,"callback5_qpc_ns").empty() && t.at(0,"close_qpc_ns")==t.at(0,"next_end_qpc_ns"));
    }
    {   // The first frame is replaced within one poll. One extra property read.
        const auto t=compare({{{1},{2,3,4},{},{}}},1);
        CHECK(t.at(0,"first_id")=="2" && t.at(0,"first_poll")=="1");
        CHECK(t.at(0,"first_stamp_ns")=="100200" && t.at(0,"first_stamp_from")=="2");
        CHECK(t.at(0,"t_selected_id")=="4" && t.at(0,"t_selected_stamp_ns")=="100400");
        CHECK(t.at(0,"t_first_id")=="2" && t.at(0,"t_last_id")=="4" && t.at(0,"t_dequeued")=="3");
    }
    {   // Held by the early poll, replaced by the regular one.
        const auto t=compare({{{1},{},{2},{3}}},1);
        CHECK(t.at(0,"first_poll")=="2" && t.at(0,"first_stamp_ns")=="100200");
        CHECK(t.at(0,"first_stamp_from")=="2" && t.at(0,"next_selected_id")=="3");
    }
    {   // A regular submission as the control. Later replacements need no read.
        const auto t=compare({{{1},{2},{},{3,4}}},0);
        CHECK(t.at(0,"first_stamp_from")=="1" && t.at(0,"first_stamp_ns")=="100200");
        CHECK(t.at(0,"t_selected_id")=="2" && t.at(0,"next_selected_id")=="4");
    }
    {   // No early poll at the second tick, for either reason.
        Script s{{{1},{},{2}}};
        s.wake_next=false;
        auto t=compare(s,0);
        CHECK(t.at(0,"next_early_state").empty() && t.at(0,"next_early_dequeued").empty());
        CHECK(t.at(0,"next_early_reason")=="5" && t.at(0,"next_wait_result")=="1");
        CHECK(t.at(0,"first_poll")=="3" && t.at(0,"end_reason")=="1");
        s.late_next=true;
        t=compare(s,0);
        CHECK(t.at(0,"next_early_reason")=="2" && t.at(0,"next_wait_result")=="0");
    }
    {   // Failed polls end the window at once. The replaced frame has no time.
        auto t=compare({{{1},{-1}}},0);
        CHECK(t.at(0,"end_reason")=="3" && t.at(0,"t_state")=="2" && t.at(0,"t_end_qpc_ns").empty());
        CHECK(!t.at(0,"t_begin_qpc_ns").empty() && t.at(0,"next_state").empty());
        t=compare({{{1},{},{2,-1}}},0);
        CHECK(t.at(0,"end_reason")=="3" && t.at(0,"next_early_state")=="2" && t.at(0,"next_early_reason")=="7");
        CHECK(t.at(0,"first_id")=="2" && t.at(0,"first_stamp_ns").empty() && t.at(0,"first_stamp_from").empty());
    }
    {   // A failed submission, the end of the stream and a new capture.
        Script s{{{1},{},{},{2}}};
        s.fail_submit=true;
        auto t=compare(s,0);
        CHECK(t.at(0,"end_reason")=="2" && t.at(0,"submit_end_qpc_ns").empty() && t.at(0,"t_state").empty());
        s.fail_submit=false;
        s.stop_after=1;
        t=compare(s,0);
        CHECK(t.at(0,"end_reason")=="5" && t.at(0,"t_state")=="1" && t.at(0,"next_early_reason").empty());
        s.stop_after=99;
        s.replace=true;
        t=compare(s,0);
        CHECK(t.at(0,"end_reason")=="4" && t.at(0,"next_state").empty() && t.at(0,"first_id").empty());
        CHECK(t.at(0,"callbacks")=="3");
    }
}

// The recorder's own guards against state from another session.
void generations() {
    auto q=std::make_unique<EarlyWindowQueue>();
    EarlyArrivals first, second;
    {
        EarlyWindow w(*q,&fake_clock);
        w.begin(&first,7);
        const auto late=first.enter(fake_clock);
        w.taken(1);
        w.submitted(); // Its time was never measured.
        w.release(&second);
        CHECK(w.is_open());
        { EarlyPoll p(false,8); p.begin(); p.end(0,false); } // Another generation.
        CHECK(!w.is_open());
        w.begin(&second,8);
        first.record(late);
        first.arrived(fake_clock,[]{});
        w.taken(1); w.stamped(0); w.submitted();
        w.begin(nullptr,9); // Replaces the open window. No notifications at all.
        w.release(&second);
        CHECK(!w.is_open());
        w.taken(3); w.stamped(5); w.submitted(); w.settled(); // Without a window.
    }
    const Table t(drain(*q));
    CHECK(t.rows.size()==3 && t.footer=="#end\t0\t3\t0");
    CHECK(t.at(0,"end_reason")=="4" && t.at(0,"callbacks")=="1" && t.at(0,"callbacks_missing")=="1");
    CHECK(t.at(0,"source_stamp_ns")=="-1" && t.at(0,"stream").empty());
    CHECK(t.at(1,"end_reason")=="5" && t.at(1,"callbacks")=="0" && t.at(1,"source_stamp_ns")=="0");
    CHECK(t.at(2,"end_reason")=="4" && t.at(2,"callbacks")=="-1" && t.at(2,"callbacks_missing").empty());
}

void limits() {
    auto fill=[](EarlyWindowQueue& q,int n) {
        EarlyArrivals a;
        EarlyWindow w(q,&fake_clock);
        for (int i=0;i<n;++i) {
            w.begin(&a,1);
            CHECK(w.is_open()==(i<256));
            if (i>=256) CHECK(!a.enter([]() -> uint64_t { CHECK(false); return 0; }).window);
            w.close(EarlyWindowEnd::stopped);
        }
    };
    for (int n:{0,255,256,257,300}) {
        auto q=std::make_unique<EarlyWindowQueue>();
        fill(*q,n);
        const Table t(drain(*q));
        CHECK(t.rows.size()==static_cast<std::size_t>((std::min)(n,256)));
        CHECK(t.footer==(n>256 ? "#end\t1\t256\t"+std::to_string(n-256) : "#end\t0\t"+std::to_string(n)+"\t0"));
        for (std::size_t i=0;i<t.rows.size();++i) CHECK(t.at(i,"row")==std::to_string(i+1));
    }
    {   // The byte limit comes first and leaves room for the footer.
        auto q=std::make_unique<EarlyWindowQueue>();
        fill(*q,300);
        const auto used=early_window_file_limit-2000;
        const auto out=drain(*q,used);
        const Table t(out);
        CHECK(!t.rows.empty() && t.rows.size()<256 && used+out.size()<=early_window_file_limit);
        CHECK(t.footer=="#end\t1\t"+std::to_string(t.rows.size())+"\t"+std::to_string(300-t.rows.size()));
    }
    for (bool throws:{false,true}) { // A failed write never reaches the sender.
        auto q=std::make_unique<EarlyWindowQueue>();
        fill(*q,3);
        q->finish();
        std::string out;
        int writes=0;
        CHECK(!q->drain([&](const std::string& s) {
            if (++writes==1) {
                if (throws) throw 1;
                return false;
            }
            out+=s;
            return true;
        }));
        CHECK(out=="\n#end\t2\t0\t3\n");
    }
    // A worker that runs alongside the sender.
    auto q=std::make_unique<EarlyWindowQueue>();
    std::string out;
    std::thread worker([&] { CHECK(q->drain([&](const std::string& s) { out+=s; return true; })); });
    fill(*q,280);
    q->finish();
    worker.join();
    CHECK(Table(out).footer=="#end\t1\t256\t24");
}
} // namespace

int main() {
    fr::readback::paired=true; // Before any row is formatted.
    options();
    format();
    arrivals();
    race();
    windows();
    generations();
    limits();
}
