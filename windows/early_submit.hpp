#pragma once
// Build 35. Portable policy for one GPU submission in the final wait before a
// tick. Independent of all diagnostics. Uses only the early drain that the wait
// performs anyway and never causes another poll, wait or retry.
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace fr::early {
// Process-local. Set once in wWinMain before starting any worker. Only
// together with readback::paired.
inline bool requested=false;
// Build 39. Only together with requested. Allows one follow-up directly behind a
// first early submission. Also selects the follow_* columns of the frame trace.
inline bool followup=false;

// Slack required before the next scheduled tick, inclusive.
constexpr uint64_t guard_ns=12'000'000;
constexpr bool has_slack(uint64_t at,uint64_t due) noexcept {
    return due>at && due-at>=guard_ns;
}

// Values are written to the frame trace. none means submitted, or for an
// Opportunity that it exists.
enum class Skip {
    none,
    // The previous tick gives no opportunity.
    no_send,    // Nothing sent from an app capture, or there is no previous tick.
    gap,        // It came after skipped ticks.
    chained,    // Its own wait already submitted early. Build 39 can still allow
                // one follow-up instead, see Opportunity::follow.
    repeated,   // It sent an image that had been sent before.
    not_empty,  // Its regular poll found a frame, or it copied or submitted.
    pending,    // Work was left in the ring or in the source texture.
    // The wait itself.
    no_drain,   // No arrival in time for the early drain.
    changed,    // Different capture or tick.
    no_frame,   // Nothing held after the drain.
    no_slack,   // Too late directly after the drain.
    disabled,   // Everything so far allows it, but the option is off.
    // Only with the option.
    stopped, unavailable, source, invalid, target,
    late        // Too late at the final check before the copy.
};

// What the capture did in its last next(), including the readback retries.
struct Work {
    bool empty{};       // The regular poll completed and left no frame.
    bool copied{}, submitted{};
    bool fresh{};       // A finished job was collected.
    unsigned early{};   // Depth of the job queued by the wait before that next().
                        // 0 none, 1 a first submission, 2 a follow-up.
    bool dirty{};
    std::size_t pending{};
};
constexpr Skip judge(const Work& w,bool gap) noexcept {
    if (gap) return Skip::gap;
    if (w.early) return Skip::chained;
    if (!w.fresh) return Skip::repeated;
    if (!w.empty || w.copied || w.submitted) return Skip::not_empty;
    if (w.dirty || w.pending) return Skip::pending;
    return Skip::none;
}

// Belongs to exactly one following wait. The caller replaces it with {} before
// anything else can happen in the next iteration, so every other path loses it.
struct Opportunity {
    Skip skip=Skip::no_send;
    uint64_t tick{}, capture{};
    unsigned depth=1;           // Of the submission that it allows.
    // Build 39. Why the early submission of tick allows no follow-up, or none if
    // it does. no_send without the option or without such a submission.
    Skip follow=Skip::no_send;
    constexpr bool eligible() const noexcept { return skip==Skip::none; }
    constexpr bool known() const noexcept { return skip!=Skip::no_send; }
};
// Call only after the whole video packet of this tick was sent from an app
// capture. capture identifies the driver instance.
//
// Build 39. AC-144/145. With hand_over a first submission can hand over once. An
// early submission needs an empty ring. If nothing was submitted after it and
// nothing is left, the fresh image just sent is that very job. A follow-up never
// hands over, so depth 3 does not exist.
constexpr Opportunity after_send(const Work& w,bool gap,uint64_t tick,uint64_t capture,
                                 bool hand_over=false) noexcept {
    Opportunity next{judge(w,gap),tick,capture};
    if (!hand_over || !w.early) return next;
    auto rest=w;
    rest.early=0;
    next.follow=w.early==1 ? judge(rest,gap) : Skip::chained;
    if (next.follow==Skip::none) {
        next.skip=Skip::none;
        next.depth=2;
    }
    return next;
}

// Borrowed callable, valid only during the call it is passed to. depth is what
// the driver records once the job is queued.
class Gate {
    void* self;
    Skip (*call)(void*);
    unsigned wanted;
public:
    template<class F> requires (!std::is_same_v<std::remove_cv_t<F>,Gate>)
    explicit Gate(F& f,unsigned depth=1) noexcept
        : self(&f), call([](void* p) { return (*static_cast<F*>(p))(); }), wanted(depth) {}
    Skip operator()() const { return call(self); }
    unsigned depth() const noexcept { return wanted; }
};

struct Attempt {
    Skip skip=Skip::no_drain;
    uint64_t drained{};      // Directly after the early drain.
    uint64_t checked{};      // The final slack check, zero if not reached.
    uint64_t begin{}, end{}; // Validation and submission, zero if not started.
    unsigned depth{};        // Of the job that reached the GPU queue, also if the
                             // submission failed after that. Zero without one.
    bool submitted() const noexcept { return skip==Skip::none; }
};

// Call at most once, directly after the early drain. tick and due belong to the
// coming tick. on_target() rechecks the foreground and the selected app.
// Driver::submit_early(gate) validates its source and the held frame, then calls
// the gate directly before the copy. A late check preserves the held
// candidate. An invalid source must never be reused. Driver::early_depth() is the
// depth of the job queued since its last next(), or zero.
// With enabled false this only reads the held state and the clock values given.
template<class Driver,class Clock,class Stopped,class Target>
Attempt attempt(const Opportunity& chance,bool enabled,Driver& driver,uint64_t tick,
                uint64_t drained,uint64_t due,Clock read_clock,Stopped stopped,Target on_target) {
    Attempt a;
    a.drained=drained;
    a.skip=[&] {
        if (!chance.eligible()) return chance.skip;
        if (chance.capture!=driver.capture_id() || chance.tick+1!=tick) return Skip::changed;
        if (!driver.holds_frame()) return Skip::no_frame;
        if (!has_slack(drained,due)) return Skip::no_slack;
        if (!enabled) return Skip::disabled;
        if (stopped()) return Skip::stopped;
        auto permit=[&] {
            if (!on_target()) return Skip::target;
            if (stopped()) return Skip::stopped;
            a.checked=read_clock();
            return has_slack(a.checked,due) ? Skip::none : Skip::late;
        };
        a.begin=read_clock();
        const auto result=driver.submit_early(Gate(permit,chance.depth));
        a.end=read_clock();
        a.depth=driver.early_depth();
        return result;
    }();
    return a;
}
} // namespace fr::early
