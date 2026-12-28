#pragma once
#include <cstdint>
#include <utility>

namespace fr::capture {
// AC-031. At most one early drain in the final timer wait. Leave enough
// slack for the normal tick path, even if an arrival races the timer.
constexpr bool can_prepare(uint64_t now, uint64_t due) noexcept {
    return due>now && due-now>=500'000 && due-now<=20'000'000;
}

// Frame is a nullable, movable handle with an explicit Close(). Always
// return superseded frames immediately, including on validation failure.
template<class Frame>
class Latest {
    Frame held{nullptr};
public:
    Latest() = default;
    Latest(const Latest&) = delete;
    Latest& operator=(const Latest&) = delete;
    ~Latest() { clear(); }
    void clear() noexcept {
        if (held) {
            try { held.Close(); } catch (...) {}
            held=nullptr;
        }
    }
    // Still owned here. Valid until the next drain, take or clear.
    const Frame& peek() const noexcept { return held; }
    Frame take() noexcept { return std::exchange(held,nullptr); }
    template<class Next>
    void drain(Next next, uint64_t& dequeued, uint64_t& superseded) {
        // A fast producer must not monopolize the capture thread.
        for (int n=0; n<8; ++n) {
            Frame f=next();
            if (!f) return;
            ++dequeued;
            if (held) ++superseded;
            clear();
            held=std::move(f);
        }
    }
};
} // namespace fr::capture
