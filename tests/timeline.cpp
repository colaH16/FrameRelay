#include "../windows/timeline.hpp"
#include <iostream>
#include <numeric>
using namespace fr::perf;
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << '\n'; return 1; } } while(false)
uint64_t count(const Gap& g,Phase p) { return g.counts[static_cast<size_t>(p)]; }
uint64_t sum(const Gap& g) { return std::accumulate(g.counts.begin(),g.counts.end(),uint64_t{}); }
int main() {
    // AC-033. Nonzero origin, adjacent intervals, early wake, late but not
    // missed, low FPS, multiple skipped slots, cumulative work and gaps.
    {
        // A 40 ms descheduling gap between capture and a 100 us socket
        // write cannot be attributed to that write.
        Timeline t(0,60);
        t.start(0,0);
        t.span(Phase::audio_read,0,1'000'000);
        t.span(Phase::audio_send,41'000'000,41'100'000);
        auto g=t.start(2,41'100'000);
        CHECK(count(g,Phase::unknown)==1 && sum(g)==1);
        t.span(Phase::audio_read,41'200'000,55'000'000);
        t.span(Phase::audio_send,55'000'500,71'000'000);
        g=t.start(4,71'000'000);
        CHECK(count(g,Phase::mixed)==1 && sum(g)==1);
    }
    constexpr uint64_t base=2'000'000'000'000;
    for (unsigned fps:{1u,60u,120u,240u}) {
        auto at=[&](uint64_t n) { return base+(n*1'000'000'000+fps-1)/fps; };
        for (auto phase:{Phase::video,Phase::audio_read,Phase::audio_send,
                         Phase::video_send,Phase::control,Phase::wake,Phase::retry_wait}) {
            Timeline t(base,fps);
            CHECK(sum(t.start(0,base))==0);
            t.mark(Phase::unknown,at(1));
            t.mark(phase,at(2)-1);
            CHECK(sum(t.start(1,at(2)-1))==0);
            t.mark(phase,at(5));
            auto g=t.start(5,at(5));
            CHECK(g.first==2 && g.last==4 && g.late_ns==at(5)-at(2));
            CHECK(count(g,phase)==3 && sum(g)==3);
            t.mark(Phase::audio_read,at(6)+500);
            t.mark(Phase::video_send,at(8));
            g=t.start(9,at(9));
            CHECK(sum(g)==3 && count(g,Phase::mixed)==1 &&
                count(g,Phase::video_send)==1 && count(g,Phase::unknown)==1);
            t.mark(Phase::control,at(10)+100);
            t.mark(Phase::video,at(10));
            CHECK(count(t.start(11,at(11)),Phase::unknown)==1);
        }
        Timeline overflow(base,fps);
        for (unsigned k=1;k<=20;++k)
            overflow.mark(k%2 ? Phase::control : Phase::video,at(k));
        auto trace=overflow.start(20,at(20));
        CHECK(sum(trace)==20 && trace.used==16 && trace.omitted==4);
        CHECK(trace.trace[1].phase==Phase::video && trace.trace[0].slots==1);
        Timeline t(base,fps);
        t.mark(Phase::control,at(1));
        CHECK(count(t.start(1,at(1)),Phase::control)==1);
        t.mark(Phase::audio_read,at(3));
        t.mark(Phase::audio_send,at(4));
        auto g=t.start(4,at(4));
        CHECK(count(g,Phase::audio_read)==1 && count(g,Phase::audio_send)==1);
        t.mark(Phase::wake,at(1'000'000'000));
        CHECK(count(t.start(1'000'000'000,at(1'000'000'000)),Phase::wake)==999'999'995);
    }
}
