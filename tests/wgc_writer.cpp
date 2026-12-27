// AC-090, AC-092. Exercise the production WGC queue against memory sinks.
#include "../windows/wgc_trace.hpp"
#include "../windows/gpu_trace.hpp"
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)
using namespace fr::perf;

namespace {
WgcEvent callback() {
    WgcEvent e;
    e.kind=cell(WgcKind::callback);
    e.stream=1;
    e.generation=3;
    e.callback_qpc_ns=123;
    return e;
}

void format_and_budget() {
    const auto header=wgc_header();
    CHECK(header=="row\tlost_before\tkind\tstream\tgeneration\ttick\tcallback_qpc_ns\twait_generation"
                  "\twatch\twait_result\tearly_reason\tearly_begin_qpc_ns\tearly_end_qpc_ns"
                  "\tregular_begin_qpc_ns\tregular_end_qpc_ns\n");
    auto notice=callback();
    CHECK(wgc_line(notice)=="0\t0\t1\t1\t3\t\t123\t\t\t\t\t\t\t\t\n");
    WgcEvent tick;
    tick.kind=cell(WgcKind::tick);
    tick.tick=0;
    tick.regular_begin_qpc_ns=unavailable;
    CHECK(wgc_line(tick)=="0\t0\t2\t\t\t0\t\t\t\t\t\t\t\t-1\t\n");

    // Serialization budget, not a rate guarantee. Model 180 s plus 60 s
    // warmup/shutdown at 240 ticks and 1,000 callbacks per second. Use
    // 19 digits for ids and QPC, with every applicable field populated.
    constexpr uint64_t seconds=240, ticks=240*seconds, callbacks=1000*seconds;
    notice.row=tick.row=ticks+callbacks;
    notice.callback_qpc_ns=notice.stream=notice.generation=INT64_MAX;
    tick.stream=tick.tick=tick.generation=tick.wait_generation=INT64_MAX;
    tick.watch=1;
    tick.wait_result=cell(WgcWait::arrival);
    tick.early_reason=cell(EarlyReason::prepare);
    tick.early_begin_qpc_ns=tick.early_end_qpc_ns=INT64_MAX;
    tick.regular_begin_qpc_ns=tick.regular_end_qpc_ns=INT64_MAX;
    const auto bytes=header.size()+ticks*wgc_line(tick).size()+callbacks*wgc_line(notice).size()+frame_footer_reserve;
    CHECK(frame_file_limit==64ull*1024*1024 && bytes<frame_file_limit);
    std::cout << "WGC modeled bytes including footer reserve: " << bytes << '\n';
}

void cap() {
    auto e=callback();
    e.row=1;
    const auto size=wgc_line(e).size();
    for (uint64_t spare : {0u,1u}) {
        // Use the real default cap. Start just at or a byte short of
        // space for two more rows, including the reserved footer.
        const auto used=frame_file_limit-frame_footer_reserve-2*size+spare;
        WgcQueue q;
        for (int i=0;i<5;++i) CHECK(q.push(callback()));
        q.finish();
        std::string out;
        CHECK(q.drain([&](const std::string& t) { out+=t; return true; },used));
        CHECK(used+out.size()<=frame_file_limit);
        CHECK(out.ends_with(spare ? "#end\t1\t1\t4\n" : "#end\t1\t2\t3\n"));
    }
}

void saturation() {
    WgcQueue q;
    for (int i=0;i<4096;++i) CHECK(q.push(callback()));
    CHECK(!q.push(callback()) && !q.push(callback()));
    bool refill=true;
    std::string out;
    CHECK(q.drain([&](const std::string& text) {
        out+=text;
        if (refill) {
            refill=false;
            CHECK(q.channel()->push(callback()));
            q.finish();
        }
        return true;
    }));
    CHECK(out.starts_with("1\t0\t1\t"));
    CHECK(out.find("\n4099\t2\t1\t")!=std::string::npos);
    CHECK(out.ends_with("#end\t0\t4097\t2\n"));
}

void concurrent_writes(std::size_t per_thread) {
    WgcQueue q;
    std::string out;
    std::thread consumer([&] {
        CHECK(q.drain([&](const std::string& text) { out+=text; return true; }));
    });
    constexpr std::size_t producers=4;
    std::array<std::thread,producers> threads;
    std::array<std::size_t,producers> written{};
    std::atomic<bool> go=false;
    for (std::size_t i=0;i<threads.size();++i) {
        threads[i]=std::thread([&,i] {
            go.wait(false);
            auto event=callback();
            event.stream=cell(i+1);
            event.generation=cell(i+11);
            for (std::size_t j=0;j<per_thread;++j) {
                event.callback_qpc_ns=cell(j+1);
                if (q.channel()->push(event)) ++written[i];
            }
        });
    }
    go.store(true);
    go.notify_all();
    std::size_t accepted=0;
    for (std::size_t i=0;i<threads.size();++i) {
        threads[i].join();
        accepted+=written[i];
    }
    q.finish();
    consumer.join();
    CHECK(accepted>0);
    if (producers*per_thread<=4096) CHECK(accepted==producers*per_thread);
    const auto footer="#end\t0\t"+std::to_string(accepted)+"\t"+
                      std::to_string(producers*per_thread-accepted)+"\n";
    CHECK(out.ends_with(footer));
    // Check row gaps, intact stream/generation pairs and per-producer order.
    std::array<Cell,producers> last{};
    uint64_t previous=0;
    std::istringstream rows(out);
    std::string line;
    while (std::getline(rows,line) && !line.starts_with("#end")) {
        std::istringstream fields(line);
        WgcEvent e;
        CHECK(fields >> e.row >> e.lost_before >> e.kind >> e.stream >> e.generation >> e.callback_qpc_ns);
        CHECK(e.row>previous && e.row<=producers*per_thread && e.lost_before==e.row-previous-1);
        previous=e.row;
        CHECK(e.kind==cell(WgcKind::callback) && e.stream>=1 && e.stream<=static_cast<Cell>(producers));
        CHECK(e.generation==e.stream+10 && wgc_line(e)==line+'\n');
        const auto i=static_cast<std::size_t>(e.stream-1);
        CHECK(written[i]>0 && e.callback_qpc_ns>last[i] && e.callback_qpc_ns<=static_cast<Cell>(per_thread));
        last[i]=e.callback_qpc_ns;
        --written[i];
    }
    for (auto n:written) CHECK(!n);
}

void shutdown_race() {
    std::shared_ptr<WgcChannel> late;
    for (int round=0;round<32;++round) {
        WgcQueue q;
        if (late) CHECK(!late->push(callback()));
        late=q.channel();
        CHECK(q.push(callback()));
        std::atomic<bool> go=false;
        bool stored=false;
        std::thread arriving([&] {
            go.wait(false);
            stored=late->push(callback());
        });
        go.store(true);
        go.notify_one();
        q.finish();
        std::string out;
        CHECK(q.drain([&](const std::string& t) { out+=t; return true; }));
        arriving.join();
        CHECK(out.ends_with(stored ? "#end\t0\t2\t0\n" : "#end\t0\t1\t0\n"));
    }
    CHECK(!late->push(callback()));
}

void failure_isolation() {
    for (bool throws : {false,true}) {
        WgcQueue q;
        FrameQueue<2> frames;
        GpuQueue<2> jobs;
        CHECK(q.push(callback()));
        CHECK(frames.push({}) && jobs.push({}));
        int writes=0;
        std::string out;
        CHECK(!q.drain([&](const std::string& text) {
            if (++writes==1) {
                CHECK(q.push(callback()));
                CHECK(frames.push({}) && jobs.push({}));
                q.finish();
                if (throws) throw 1;
                return false;
            }
            out+=text;
            return true;
        }));
        CHECK(out=="\n#end\t2\t0\t2\n" && writes==2);
        auto check_other=[&](auto& trace) {
            trace.finish();
            out.clear();
            CHECK(trace.drain([&](const std::string& text) { out+=text; return true; }));
            CHECK(out.ends_with("#end\t0\t2\t0\n"));
        };
        check_other(frames);
        check_other(jobs);
    }
    WgcQueue empty;
    empty.finish();
    CHECK(!empty.drain([](const std::string&) { return false; }));
}
} // namespace

int main() {
    format_and_budget();
    cap();
    saturation();
    concurrent_writes(1024); // At capacity even if the worker never runs.
    concurrent_writes(5000); // Exercise wraparound and account for any losses.
    shutdown_race();
    failure_isolation();
}
