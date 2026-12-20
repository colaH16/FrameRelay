// AC-012: C++20 native receiver statistics
#pragma once
#include <cstdint>

namespace fr {

// Not thread-safe: all access must be under an external lock.
// The caller decides the time window and calls publish() whenever it elapses.
struct MediaStats {
    double fps = 0.0;           // video frames per second in the last published window
    double mbps = 0.0;          // decimal megabits per second (1 Mbps = 1e6 bit/s), video + audio
    bool ready = false;         // true after the first valid publish() since reset()
    std::uint64_t skipped = 0;  // missed video send slots since reset(), saturating

    // Call once for each accepted, complete media packet.
    // `bytes` includes the header; one byte counter covers both video and audio.
    // Only video sequence numbers are used to find gaps.
    void add(bool video, std::uint64_t sequence, std::uint64_t bytes) noexcept {
        window_bytes_ = sat_add(window_bytes_, bytes);
        if (!video) return;
        window_frames_ = sat_add(window_frames_, 1);
        if (!have_seq_) {               // the first video packet can have any sequence and counts no misses
            have_seq_ = true;
            high_seq_ = sequence;
            return;
        }
        if (sequence > high_seq_) {     // repeated or out-of-order packets never move the high watermark
            skipped = sat_add(skipped, sequence - high_seq_ - 1);
            high_seq_ = sequence;
        }
    }

    // Call when the window has elapsed, even if no packets arrived. Returns false
    // and changes nothing when elapsed_ns == 0. Otherwise it sets the rates from
    // the actual elapsed time and clears only the window counts.
    bool publish(std::uint64_t elapsed_ns) noexcept {
        if (elapsed_ns == 0) return false;
        const double ns = static_cast<double>(elapsed_ns);
        fps  = static_cast<double>(window_frames_) * 1e9 / ns;
        mbps = static_cast<double>(window_bytes_) * 8e3 / ns;  // bits / s / 1e6
        ready = true;
        window_frames_ = 0;
        window_bytes_ = 0;
        return true;
    }

    void reset() noexcept { *this = MediaStats{}; }

private:
    static constexpr std::uint64_t kMax = ~std::uint64_t{0};  // avoids the Windows min/max macros
    static constexpr std::uint64_t sat_add(std::uint64_t a, std::uint64_t b) noexcept {
        return a > kMax - b ? kMax : a + b;
    }

    std::uint64_t window_frames_ = 0;
    std::uint64_t window_bytes_ = 0;
    std::uint64_t high_seq_ = 0;
    bool have_seq_ = false;
};

} // namespace fr
