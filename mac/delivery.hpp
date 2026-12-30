// AC-048/049. One socket reader, one ordered delivery worker per split session.
#pragma once
#include "media_buffer.hpp"
#include "trace_row.hpp"
#include <algorithm>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fr::rx {

struct DeliveryStats {
    // One session at a time. A worker is always joined before another starts.
    std::atomic<bool> cancel{}, failed{};
    std::atomic<uint64_t> since{}, completed{}, discarded{}, waits{}, wait_ns{}, max_wait_ns{};
    // Publish a coherent waiting-only pair to the dock without locking the reader.
    std::atomic<uint64_t> waiting{};
    void reset() noexcept {
        waiting = 0;
        cancel = failed = false;
        since = completed = discarded = waits = wait_ns = max_wait_ns = 0;
    }
    bool overdue(uint64_t limit) const noexcept {
        const auto start = since.load();
        return start && now() - start >= limit;
    }
};

struct Packet {
    MediaBuffer<uint8_t> bytes;
    Header header{};
    Row row{};
    uint64_t token{};
    bool occupied{};
};

// Two more video slots cover the packet in delivery and the one being filled.
// Payloads grow on first use and count toward the shared MediaBuffer cap.
struct Depth {
    size_t waiting_videos, audio_slots;
    uint32_t audio_frames;
};
inline constexpr Depth normal_depth{1, 18, sample_rate / 10};
// 700 ms of audio. Slots cover 128-frame packets, plus delivery and fill.
inline constexpr uint32_t large_audio_frames = sample_rate * 7 / 10;
inline constexpr Depth large_depth{36, (large_audio_frames + 127) / 128 + 2, large_audio_frames};

class Delivery {
    DeliveryStats &stats;
    const uint64_t limit;
    const Depth depth;
    const size_t videos = depth.waiting_videos + 2, slots = videos + depth.audio_slots;
    std::function<bool(Packet&)> output;
    std::function<void(Packet&)> publish;
    std::function<void()> interrupt;
    std::unique_ptr<Packet[]> pool = std::make_unique<Packet[]>(slots);
    std::vector<Packet*> queue = std::vector<Packet*>(slots);
    std::mutex mutex;
    std::condition_variable cv;
    size_t front{}, count{}, video_count{};
    uint32_t audio_frames{};
    uint64_t queued_bytes{};
    bool busy{}, stopping{};
    Packet *awaiting_header{};
    void publish_depth() noexcept {
        stats.waiting.store((uint64_t(video_count) << 32) | audio_frames, std::memory_order_relaxed);
    }
    // Producer only, and only while recording. Restarts with each recording.
    struct Meter {
        uint64_t token{}, video{}, audio{}, bytes{}, saturated{}, saturated_ns{}, drains{}, drain_ns{};
    } totals;
    std::thread worker; // Last. Everything above must exist before it starts.

    Meter &meter(uint64_t token) noexcept {
        if (totals.token != token) {
            totals = {};
            totals.token = token;
        }
        return totals;
    }

    bool halted() const noexcept { return stats.cancel || stats.failed; }
    static bool audio(const Packet &p) noexcept { return p.header.type == Audio; }

    // No socket access, logging or OBS callbacks while holding the queue lock.
    void run() noexcept {
        std::unique_lock lock(mutex);
        for (;;) {
            cv.wait(lock, [&] { return count || stopping; });
            if (!count) return;
            Packet &p = *queue[front];
            front = (front + 1) % slots;
            --count;
            queued_bytes -= p.header.size;
            if (audio(p)) audio_frames -= p.header.frames;
            else --video_count;
            publish_depth();
            busy = true;
            cv.notify_all();
            lock.unlock();

            bool done = false;
            if (!halted()) {
                if (p.token) p.row.queue_wait = now() - p.row.body.end;
                try { done = output(p); } catch (...) { done = false; }
            }
            if (done) ++stats.completed;
            else ++stats.discarded;
            // A disconnect cancels *future* work. It cannot undo a stall
            // already incurred by a callback still using the source.
            if ((stats.overdue(limit) || (!done && !stats.cancel)) && !stats.failed.exchange(true))
                interrupt();

            lock.lock();
            stats.since = count ? now() : 0;
            if (p.token) {
                // The reader timestamps the next header, even if this fast
                // delivery finished first. No following media can be queued
                // before that timestamp. Never wait on the file writer.
                cv.wait(lock, [&] { return awaiting_header != &p || stopping; });
                p.row.delivered = done;
                lock.unlock();
                publish(p);
                lock.lock();
            }
            p.occupied = busy = false;
            if (count && !stats.since) stats.since = now();
            cv.notify_all();
        }
    }

    template<typename Ready>
    bool wait(std::unique_lock<std::mutex> &lock, Ready ready, uint64_t *waited) {
        if (halted()) return false;
        if (ready()) return true;
        const auto start = now();
        ++stats.waits;
        do {
            if (stats.overdue(limit)) {
                if (!stats.failed.exchange(true)) {
                    lock.unlock();
                    interrupt();
                    lock.lock();
                }
                break;
            }
            // Cancellation may originate from OBS without owning this session.
            cv.wait_for(lock, std::chrono::milliseconds(5));
        } while (!halted() && !ready());
        const auto ns = now() - start;
        stats.wait_ns += ns;
        if (ns > stats.max_wait_ns) stats.max_wait_ns = ns;
        if (waited) *waited += ns;
        return !halted();
    }

public:
    static constexpr uint64_t timeout = 1'000'000'000;
    Delivery(DeliveryStats &s, std::function<bool(Packet&)> deliver,
             std::function<void(Packet&)> record, std::function<void()> wake,
             uint64_t timeout_ns = timeout, Depth size = normal_depth)
        : stats(s), limit(timeout_ns), depth(size), output(std::move(deliver)), publish(std::move(record)),
          interrupt(std::move(wake)), worker(&Delivery::run, this) {}
    Delivery(const Delivery&) = delete;
    ~Delivery() {
        // Cancel queued work at disconnect. Never detach a callback using this source.
        stats.cancel = true;
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        cv.notify_all();
        worker.join();
        stats.waiting = 0;
        stats.since = 0;
    }

    Packet *acquire(const Header &h, Row *row) {
        std::unique_lock lock(mutex);
        Packet *slot = nullptr;
        const bool sound = h.type == Audio;
        if (!wait(lock, [&] {
            for (size_t i = sound ? videos : 0; i < (sound ? slots : videos); ++i)
                if (!pool[i].occupied) { slot = &pool[i]; return true; }
            return false;
        }, row ? &row->backpressure : nullptr)) return nullptr;
        slot->occupied = true;
        slot->header = h;
        slot->token = 0;
        return slot;
    }

    // A single oversized but valid audio packet is admitted to an empty audio
    // queue. The wire format allows up to 250 ms per packet.
    bool submit(Packet &p, const Row *row, uint64_t token) {
        p.token = token;
        if (token) {
            p.row = *row;
            p.row.split = true;
        }
        std::unique_lock lock(mutex);
        if (!wait(lock, [&] {
            return audio(p) ? !audio_frames || audio_frames + p.header.frames <= depth.audio_frames
                            : video_count < depth.waiting_videos;
        }, token ? &p.row.backpressure : nullptr)) {
            ++stats.discarded;
            return false;
        }
        if (!busy && !count) stats.since = now();
        if (audio(p)) audio_frames += p.header.frames;
        else ++video_count;
        queued_bytes += p.header.size;
        queue[(front + count++) % slots] = &p;
        publish_depth();
        if (token) {
            p.row.queue_depth = count;
            // Occupancy only rises here, so this observes every peak.
            auto &m = meter(token);
            m.video = std::max<uint64_t>(m.video, video_count);
            m.audio = std::max<uint64_t>(m.audio, audio_frames);
            m.bytes = std::max(m.bytes, queued_bytes);
            if (p.row.backpressure) {
                ++m.saturated;
                m.saturated_ns += p.row.backpressure;
            }
            p.row.queued_video = video_count;
            p.row.queued_audio = audio_frames;
            p.row.queued_bytes = queued_bytes;
            p.row.high_video = m.video;
            p.row.high_audio = m.audio;
            p.row.high_bytes = m.bytes;
            p.row.saturated = m.saturated;
            p.row.saturated_ns = m.saturated_ns;
            p.row.drains = m.drains;
            p.row.drain_ns = m.drain_ns;
            awaiting_header = &p;
        }
        cv.notify_all();
        return true;
    }

    // Called once by the sole producer after a traced submit, at the start
    // of the next header read. The worker holds the slot until this point.
    void header_started(uint64_t entered) {
        std::lock_guard lock(mutex);
        if (!awaiting_header) return;
        awaiting_header->row.next = entered;
        awaiting_header = nullptr;
        cv.notify_all();
    }

    // Control and format boundaries. A traced wait appears on the next media row.
    bool drain(uint64_t token = 0) {
        std::unique_lock lock(mutex);
        uint64_t waited = 0;
        const bool ok = wait(lock, [&] { return !count && !busy; }, token ? &waited : nullptr);
        if (waited) {
            auto &m = meter(token);
            ++m.drains;
            m.drain_ns += waited;
        }
        return ok;
    }
};
} // namespace fr::rx
