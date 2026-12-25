#pragma once
// AC-073. Portable policy for the opt-in second readback pass.
#include <cstddef>
#include <cstdint>
#include <utility>

namespace fr::readback {
// Process-local. Set once in wWinMain before starting any worker.
inline bool requested=false;

// AC-073. Slack required before the next scheduled tick, inclusive. Leaves
// headroom at 60 fps for the readback copy and the video write that follows.
// It only bounds when a retry may start, not how long either one takes.
constexpr uint64_t guard_ns=10'000'000;
constexpr bool has_slack(uint64_t at,uint64_t due) noexcept {
    return due>at && due-at>=guard_ns;
}
constexpr bool active(bool option,uint32_t fps) noexcept { return option && fps==60; }

enum class Outcome { unavailable, fresh, no_prior, deadline, success, busy, error };
constexpr bool attempted(Outcome o) noexcept {
    return o==Outcome::success || o==Outcome::busy || o==Outcome::error;
}

// Offers the oldest count slots to read(slot, older), newest first. The first
// finished one is consumed together with everything older. Slots beyond count
// stay queued. If read throws, the ring is unchanged.
template<class Read>
bool collect_newest(std::size_t& oldest,std::size_t& pending,std::size_t count,
                    std::size_t capacity,Read read) {
    for (std::size_t i=count; i-->0;) {
        if (!read((oldest+i)%capacity,i)) continue;
        oldest=(oldest+i+1)%capacity;
        pending-=i+1;
        return true;
    }
    return false;
}

// Result of the normal pass of one tick. take() grants at most one retry.
class Pass {
    bool missed_=false;
    std::size_t prior_=0;
public:
    void begin() noexcept { *this={}; }
    void finish(bool fresh,std::size_t pending,bool submitted) noexcept {
        missed_=!fresh;
        prior_=fresh ? 0 : pending-(submitted ? 1u : 0u);
    }
    bool missed() const noexcept { return missed_; }
    std::size_t prior() const noexcept { return prior_; }
    std::size_t take() noexcept { return std::exchange(prior_,std::size_t{0}); }
};
} // namespace fr::readback
