// AC-048/049. One socket reader, one ordered delivery worker per split session.
#pragma once
#include "media_buffer.hpp"
#include "trace_row.hpp"
#include <array>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace fr::rx {

struct DeliveryStats {
    // One session at a time. A worker is always joined before another starts.
    std::atomic<bool> cancel{}, failed{};
    std::atomic<uint64_t> since{}, completed{}, discarded{}, waits{}, wait_ns{}, max_wait_ns{};
    void reset() noexcept {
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

class Delivery {
    static constexpr size_t videos = 3, slots = videos + 18;
    static constexpr uint32_t audio_limit = sample_rate / 10;
    DeliveryStats &stats;
    const uint64_t limit;
    std::function<bool(Packet&)> output;
    std::function<void(Packet&)> publish;
    std::function<void()> interrupt;
    std::array<Packet, slots> pool{};
    std::array<Packet*, slots> queue{};
    std::mutex mutex;
    std::condition_variable cv;
    size_t front{}, count{}, video_count{};
    uint32_t audio_frames{};
    bool busy{}, stopping{};
    Packet *awaiting_header{};
    std::thread worker;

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
            if (audio(p)) audio_frames -= p.header.frames;
            else --video_count;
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
    bool wait(std::unique_lock<std::mutex> &lock, Ready ready, Row *row) {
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
        if (row) row->backpressure += ns;
        return !halted();
    }

public:
    static constexpr uint64_t timeout = 1'000'000'000;
    Delivery(DeliveryStats &s, std::function<bool(Packet&)> deliver,
             std::function<void(Packet&)> record, std::function<void()> wake,
             uint64_t timeout_ns = timeout)
        : stats(s), limit(timeout_ns), output(std::move(deliver)), publish(std::move(record)),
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
        }, row)) return nullptr;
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
            return audio(p) ? !audio_frames || audio_frames + p.header.frames <= audio_limit
                            : !video_count;
        }, token ? &p.row : nullptr)) {
            ++stats.discarded;
            return false;
        }
        if (!busy && !count) stats.since = now();
        if (audio(p)) audio_frames += p.header.frames;
        else ++video_count;
        queue[(front + count++) % slots] = &p;
        if (token) {
            p.row.queue_depth = count;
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

    bool drain() {
        std::unique_lock lock(mutex);
        return wait(lock, [&] { return !count && !busy; }, nullptr);
    }
};
} // namespace fr::rx
