#pragma once
// AC-073. Portable policy for the opt-in second readback pass.
#include <cstddef>
#include <cstdint>
#include <utility>

namespace fr::readback {
// Process-local. Set once in wWinMain before starting any worker.
inline bool requested=false;
// AC-080. Only with requested. Moves the one retry pass later in the tick.
inline bool delayed=false;
inline bool four_ms=false;
// Build 33. Only with four_ms. Allows one more look at the same older slot.
// Also selects the second_* columns of the frame trace.
inline bool paired=false;
constexpr unsigned mode_code(bool on,bool late,bool longer=false,bool pair=false) noexcept {
    if (!on) return 0;
    if (!late) return 1;
    if (!longer) return 2;
    return pair ? 4 : 3;
}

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
    bool submitted_=false;
    bool repeatable_=false;
    std::size_t prior_=0;
    uint64_t missed_at_=0;
public:
    void begin() noexcept { *this={}; }
    // at is the time right after a missed collection, on the sender's clock.
    void finish(bool fresh,std::size_t pending,bool submitted,uint64_t at=0) noexcept {
        missed_=!fresh;
        submitted_=submitted;
        repeatable_=false;
        prior_=fresh ? 0 : pending-(submitted ? 1u : 0u);
        missed_at_=fresh ? 0 : at;
    }
    bool missed() const noexcept { return missed_; }
    std::size_t prior() const noexcept { return prior_; }
    uint64_t missed_at() const noexcept { return missed_at_; }
    // AC-080. Older work is pending and this tick queued more behind it.
    bool eligible() const noexcept { return missed_ && prior_ && submitted_; }
    std::size_t take() noexcept { return std::exchange(prior_,std::size_t{0}); }
    // Build 33. Call after a retry found all count older slots still busy. The
    // ring cannot move before the next begin(), so a single older slot is still
    // the oldest one, directly in front of this tick's submission.
    void retry_busy(std::size_t count) noexcept { repeatable_=missed_ && submitted_ && count==1; }
    bool repeatable() const noexcept { return repeatable_; }
    bool take_repeat() noexcept { return std::exchange(repeatable_,false); }
};

// AC-080/081. The retry aims at this time after the first miss. A wait also
// needs the margin on top of the guard that the retry itself requires.
constexpr uint64_t delay_ns=1'000'000, delay_margin_ns=500'000;
constexpr uint64_t long_delay_ns=4'000'000;
// AC-100. Bound the fallback timeout, not the scheduled tick or the GPU.
constexpr unsigned timeout_ms(uint64_t ns,bool longer) noexcept {
    if (!longer) return 2;
    if (ns>=long_delay_ns) return 5;
    return static_cast<unsigned>((ns+999'999)/1'000'000)+1;
}

// Values are written to the frame trace. Every state except stopped continues
// with the ordinary retry and its own slack check.
enum class DelayState {
    none, no_submission, elapsed, no_slack, waited, timed_out, failed, stopped
};
struct Delay {
    DelayState state{};
    uint64_t requested{}, begin{}, end{}; // Zero unless a wait was started.
    bool waited() const noexcept { return requested!=0; }
    uint64_t duration() const noexcept { return end>begin ? end-begin : 0; }
    uint64_t oversleep() const noexcept {
        return duration()>requested ? duration()-requested : 0;
    }
};

// Calls wait(ns) at most once. It must be bounded, must not throw and returns
// waited, timed_out or failed. The caller must not retry or send if stopped.
template<class Clock,class Stopped,class Wait>
Delay delay(const Pass& pass,uint64_t due,Clock read_clock,Stopped stopped,Wait wait,
            bool longer=false) {
    Delay d;
    if (!pass.missed() || !pass.prior()) return d;
    if (stopped()) { d.state=DelayState::stopped; return d; }
    if (!pass.eligible()) { d.state=DelayState::no_submission; return d; }
    const uint64_t at=read_clock();
    const uint64_t passed=at>pass.missed_at() ? at-pass.missed_at() : 0;
    const auto target=longer ? long_delay_ns : delay_ns;
    if (passed>=target) { d.state=DelayState::elapsed; return d; }
    const uint64_t rest=target-passed;
    if (due<=at || due-at<guard_ns+rest+delay_margin_ns) {
        d.state=DelayState::no_slack;
        return d;
    }
    d.requested=rest;
    d.begin=at;
    d.state=wait(rest);
    d.end=read_clock();
    if (stopped()) d.state=DelayState::stopped;
    return d;
}

// Build 33. Why the second look did not happen. Values are written to the frame
// trace. none means it was attempted, or that no older work was pending.
enum class SecondSkip {
    none, not_single, not_waited, first_not_busy, unavailable, stopped, no_slack
};
struct Second {
    SecondSkip skip{};
    Outcome outcome=Outcome::unavailable; // success, busy or error if attempted.
    uint64_t checked{};     // Time of the slack check, zero if not reached.
    uint64_t begin{}, end{}; // The whole call, with the copy on success.
    bool attempted() const noexcept { return fr::readback::attempted(outcome); }
    // The one result of this tick for all aggregates.
    Outcome merged(Outcome first) const noexcept { return attempted() ? outcome : first; }
};

// pass is the state before the retry, first the result of that retry. ready says
// that the capture still offers the same slot and has an image to repeat.
// Calls read() at most once, directly after the stop and slack checks. It must
// not wait and returns success, busy or error.
template<class Clock,class Stopped,class Read>
Second second_look(const Pass& pass,const Delay& pause,Outcome first,bool ready,uint64_t due,
                   Clock read_clock,Stopped stopped,Read read) {
    Second s;
    if (!pass.missed() || !pass.prior()) return s;
    if (pause.state==DelayState::stopped) { s.skip=SecondSkip::stopped; return s; }
    if (pass.prior()!=1) { s.skip=SecondSkip::not_single; return s; }
    if (!pass.eligible() || pause.state!=DelayState::waited) {
        s.skip=SecondSkip::not_waited;
        return s;
    }
    if (first!=Outcome::busy) { s.skip=SecondSkip::first_not_busy; return s; }
    if (!ready) { s.skip=SecondSkip::unavailable; return s; }
    if (stopped()) { s.skip=SecondSkip::stopped; return s; }
    s.checked=read_clock();
    if (!has_slack(s.checked,due)) { s.skip=SecondSkip::no_slack; return s; }
    s.begin=s.checked;
    s.outcome=read();
    s.end=read_clock();
    return s;
}
} // namespace fr::readback
