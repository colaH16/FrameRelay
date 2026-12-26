#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>

namespace fr::perf {
// AC-033. A skipped slot k has lost its entire interval [k,k+1).
// The phase occupying it describes observed elapsed time, not causality.
// AC-082. New phases go after unknown. The numbers and columns are logged.
enum class Phase { control, video, audio_read, audio_send, video_send, wake, mixed, unknown, retry_wait, count };
struct Gap {
    std::array<uint64_t,static_cast<std::size_t>(Phase::count)> counts{};
    uint64_t first{}, last{}, late_ns{};
    // Ordered, bounded phase runs. Even a long single stall needs one run.
    struct Run { Phase phase{}; uint64_t slots{}; };
    std::array<Run,16> trace{};
    std::size_t used=0;
    uint64_t omitted=0;
};
class Timeline {
    static constexpr uint64_t second=1'000'000'000;
    uint64_t origin, previous, expected=0, cursor=0;
    uint32_t fps;
    unsigned partial=0;
    Gap gap{};
    bool invalid=false;

    uint64_t index(uint64_t elapsed) const noexcept {
        return elapsed/second*fps + (elapsed%second)*fps/second;
    }
    // First integer nanosecond that makes floor(elapsed*fps/second) == n.
    uint64_t boundary(uint64_t n) const noexcept {
        return n/fps*second + ((n%fps)*second+fps-1)/fps;
    }
    static constexpr unsigned bit(Phase p) noexcept {
        return 1u<<static_cast<unsigned>(p);
    }
    static Phase classify(unsigned phases) noexcept {
        const unsigned known=phases & ~bit(Phase::unknown);
        if (known & (known-1)) return Phase::mixed;
        if (!known || phases!=known) return Phase::unknown;
        return static_cast<Phase>(std::countr_zero(known));
    }
    void add(Phase p,uint64_t n=1) noexcept {
        if (!n) return;
        gap.counts[static_cast<std::size_t>(p)]+=n;
        if (!gap.omitted && gap.used && gap.trace[gap.used-1].phase==p)
            gap.trace[gap.used-1].slots+=n;
        else if (gap.used<gap.trace.size()) gap.trace[gap.used++]={p,n};
        else gap.omitted+=n;
    }
public:
    Timeline(uint64_t start_ns,uint32_t rate) noexcept :
        origin(start_ns),previous(start_ns),fps(rate) {}

    // Close [previous,at). Only the first and last slots can be partial.
    // Even a very long stall requires constant space and time.
    void mark(Phase p,uint64_t at) noexcept {
        if (p>=Phase::count) p=Phase::unknown;
        if (at<previous || at<origin) { invalid=true; return; }
        const auto elapsed=at-origin;
        const auto end=index(elapsed);
        if (at==previous || end<cursor) { previous=at; return; }
        previous=at;
        const auto start=boundary(cursor);
        if (elapsed<=start) return;
        partial|=bit(p);
        if (end==cursor) return;
        add(classify(partial));
        add(p,end-cursor-1);
        cursor=end;
        partial=elapsed>boundary(end) ? bit(p) : 0;
    }

    // A thread may be descheduled between two measurements. Never charge
    // that time to whichever operation happened to run next.
    void span(Phase p,uint64_t begin,uint64_t end) noexcept {
        mark(Phase::unknown,begin);
        mark(p,end);
    }

    Gap start(uint64_t tick,uint64_t at) noexcept {
        mark(Phase::unknown,at);
        if (tick>expected) {
            if (invalid || cursor!=tick) {
                gap={};
                add(Phase::unknown,tick-expected);
            }
            gap.first=expected;
            gap.last=tick-1;
            if (at>=origin && at-origin>=boundary(expected))
                gap.late_ns=at-origin-boundary(expected);
        } else gap={};
        expected=cursor=tick+1;
        previous=at;
        invalid=false;
        partial=0;
        auto result=gap;
        gap={};
        return result;
    }
};
} // namespace fr::perf
