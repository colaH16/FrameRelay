#pragma once

// AC-174, AC-176. Recovery policy and worker-to-server queue, free of Windows
// types so that both are tested without a playback device.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace audio_recovery {
// The values are shared with the remote control report. Do not renumber.
enum class State : uint32_t { Opening = 0, Ready = 1, Unavailable = 2, Unsupported = 3, Error = 4 };

// Identity of an opened mix. Compared in memory only. Never log or transmit it.
struct Endpoint {
    std::wstring id;
    std::vector<unsigned char> mix;
    // Hardware format may change while the shared engine remains float32.
    std::vector<unsigned char> hardware{};
    bool absent = false;
    bool operator==(const Endpoint&) const = default;
};

// A healthy stream is replaced only by a positive observation. A failed lookup
// is not evidence of a change, since a removed device also fails its stream.
inline bool moved(const Endpoint& current, const Endpoint& found)
{
    return found.absent || (!found.id.empty() &&
           (found.id != current.id || (!found.mix.empty() && found.mix != current.mix) ||
            (!found.hardware.empty() && found.hardware != current.hardware)));
}

// Compare two attempts, even if both were refused. A missing property
// during a probe does not mean the endpoint changed.
inline bool changed_retry(const Endpoint& old, const Endpoint& next)
{
    return next.absent ? !old.absent : moved(old, next);
}

inline bool refresh_mix(uint32_t known, uint32_t epoch, uint32_t before, uint32_t state)
{
    return (known && epoch != known) ||
           (before != state && state != static_cast<uint32_t>(State::Opening));
}

struct Status {
    uint32_t epoch, state, channels;
};

struct Chunk {
    std::vector<float> samples;
    uint64_t timestamp_ns = 0;
    uint32_t channels = 0;
};

// Every stream belongs to a generation. Anything published for an older one is
// rejected under the same lock that starts the new one.
class Queue {
public:
    // Half a second at 48 kHz, always more than the largest accepted packet.
    static constexpr std::size_t max_frames = 24000;
    static constexpr std::size_t max_chunks = 512;

    void restart()
    {
        std::lock_guard lock(mutex_);
        begin();
    }

    // Starts a new generation unless a restart already did. On false the caller
    // still owns the old number and must pick up the newer request.
    bool renew(uint64_t& generation)
    {
        std::lock_guard lock(mutex_);
        if (generation != generation_) return false;
        begin();
        generation = generation_;
        return true;
    }

    bool publish(uint64_t generation, State state, uint32_t channels = 0)
    {
        std::lock_guard lock(mutex_);
        if (generation != generation_) return false;
        state_ = state;
        channels_ = state == State::Ready ? channels : 0;
        return true;
    }

    // A stalled consumer loses the oldest audio, never the live edge.
    bool push(uint64_t generation, Chunk&& chunk)
    {
        std::lock_guard lock(mutex_);
        if (generation != generation_) return false;
        const auto added = count(chunk);
        if (!added || added > max_frames) return true;
        while (!chunks_.empty() && (frames_ + added > max_frames || chunks_.size() >= max_chunks)) {
            frames_ -= count(chunks_.front());
            chunks_.pop_front();
        }
        chunks_.push_back(std::move(chunk));
        frames_ += added;
        return true;
    }

    bool next(Chunk& chunk, uint32_t* epoch = nullptr)
    {
        std::lock_guard lock(mutex_);
        if (chunks_.empty()) return false;
        if (epoch) *epoch = static_cast<uint32_t>(generation_);
        frames_ -= count(chunks_.front());
        chunk = std::move(chunks_.front());
        chunks_.pop_front();
        return true;
    }

    Status status() const
    {
        std::lock_guard lock(mutex_);
        return {static_cast<uint32_t>(generation_), static_cast<uint32_t>(state_), channels_};
    }

    uint64_t generation() const
    {
        std::lock_guard lock(mutex_);
        return generation_;
    }
    State state() const
    {
        std::lock_guard lock(mutex_);
        return state_;
    }
    uint32_t channels() const
    {
        std::lock_guard lock(mutex_);
        return channels_;
    }

private:
    static std::size_t count(const Chunk& chunk)
    {
        return chunk.channels ? chunk.samples.size() / chunk.channels : 0;
    }
    void begin()
    {
        ++generation_;
        chunks_.clear();
        frames_ = 0;
        channels_ = 0;
        state_ = State::Opening;
    }

    mutable std::mutex mutex_;
    std::deque<Chunk> chunks_;
    std::size_t frames_ = 0;
    uint64_t generation_ = 1;
    uint32_t channels_ = 0;
    State state_ = State::Opening;
};

// Worker-only schedule in milliseconds. Silence never reaches this class, so an
// idle endpoint cannot be mistaken for a broken one.
class Schedule {
public:
    static constexpr uint64_t coalesce_ms = 250;
    static constexpr uint64_t check_ms = 2000;
    static constexpr uint64_t settled_ms = 5000;

    // Manual request or an observed change of endpoint. Open at once.
    void reset(uint64_t now)
    {
        open_ = false;
        quick_ = true;
        failures_ = 0;
        attempt_ = now;
        check_ = never;
    }

    // Device notification. The first one fixes the deadline, so that a burst is
    // merged without being able to postpone recovery forever.
    void changed(uint64_t now)
    {
        check_ = (std::min)(check_, now + coalesce_ms);
        if (open_) return;
        failures_ = 0;
        attempt_ = (std::min)(attempt_, now + coalesce_ms);
    }

    void opened(uint64_t now)
    {
        open_ = true;
        opened_ = now;
        check_ = now + check_ms;
    }

    void failed(uint64_t now)
    {
        open_ = false;
        attempt_ = now + backoff();
        check_ = now + check_ms;
    }

    // An open stream broke. Returns whether the quick attempt was already spent,
    // in which case the reason is worth showing during the longer wait.
    bool lost(uint64_t now)
    {
        if (now - opened_ >= settled_ms) {
            failures_ = 0;
            quick_ = true;
        }
        open_ = false;
        const bool repeated = !quick_;
        attempt_ = now + (repeated ? backoff() : coalesce_ms);
        quick_ = false;
        check_ = now + check_ms;
        return repeated;
    }

    void checked(uint64_t now) { check_ = now + check_ms; }
    bool should_open(uint64_t now) const { return !open_ && now >= attempt_; }
    bool should_check(uint64_t now) const { return now >= check_; }
    uint64_t wait(uint64_t now) const
    {
        const auto due = open_ ? check_ : (std::min)(attempt_, check_);
        return due > now ? due - now : 0;
    }

private:
    static constexpr uint64_t never = (std::numeric_limits<uint64_t>::max)();
    uint64_t backoff()
    {
        constexpr uint64_t delays[]{1000, 2000, 5000};
        const auto delay = delays[failures_];
        if (failures_ < 2) ++failures_;
        return delay;
    }

    bool open_ = false, quick_ = true;
    std::size_t failures_ = 0;
    uint64_t attempt_ = 0, check_ = never, opened_ = 0;
};
} // namespace audio_recovery
