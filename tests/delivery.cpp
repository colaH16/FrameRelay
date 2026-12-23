// AC-048/049. Exercise the B queue with a gated stand-in for the OBS callback.
#include "../mac/delivery.hpp"
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

using namespace std::chrono_literals;
using namespace fr;
using namespace fr::rx;

#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; std::abort(); } } while (0)

template<class Predicate>
static void eventually(Predicate ready)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!ready()) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

struct Gate {
    std::promise<void> entered;
    std::promise<void> release;
    std::future<void> entered_future = entered.get_future();
    std::future<void> released = release.get_future();

    void pause()
    {
        entered.set_value();
        CHECK(released.wait_for(5s) == std::future_status::ready);
    }

    void wait_until_entered()
    {
        CHECK(entered_future.wait_for(3s) == std::future_status::ready);
    }
};

static Header media(Kind kind, uint64_t sequence, uint32_t frames = 480)
{
    Header h{signature, kind, 0, 0, 0, frames, 9007199254740993ULL + sequence, sequence,
             0, profile(true, 8)};
    if (kind == Audio) {
        h.size = frames * audio_frame;
    } else {
        h.width = 16;
        h.height = 4;
        h.frames = 1;
        h.fps = 60;
        h.size = fr::bytes(kind, h.width, h.height);
    }
    CHECK(valid(h));
    return h;
}

static uint8_t payload(const Header &h, size_t offset)
{
    return static_cast<uint8_t>(h.sequence + offset);
}

static Packet &prepare(Delivery &delivery, const Header &h)
{
    auto *packet = delivery.acquire(h, nullptr);
    CHECK(packet);
    packet->bytes.resize(h.size);
    for (size_t i = 0; i < h.size; ++i)
        packet->bytes.data()[i] = payload(h, i);
    return *packet;
}

static bool submit(Delivery &delivery, Packet &packet)
{
    const auto &h = packet.header;
    Row row{};
    row.sequence = h.sequence;
    row.timestamp = h.timestamp;
    row.kind = h.type;
    row.body_bytes = h.size;
    row.body.end = now();
    if (!delivery.submit(packet, &row, h.sequence)) return false;
    delivery.header_started(now());
    return true;
}

static void verify_payload(const Packet &packet, const Header &expected)
{
    const auto &h = packet.header;
    CHECK(h.sequence == expected.sequence && h.timestamp == expected.timestamp);
    CHECK(h.type == expected.type && h.size == expected.size && h.frames == expected.frames);
    CHECK(h.profile == expected.profile && h.width == expected.width &&
          h.height == expected.height && h.fps == expected.fps);
    CHECK(packet.bytes.size() >= h.size);
    for (size_t i = 0; i < h.size; ++i)
        CHECK(packet.bytes.data()[i] == payload(h, i));
}

// The reader can receive and submit later packets while the first callback is held.
// An additional video body fits in the third slot and queues only after space opens.
static void split_progress_and_order()
{
    DeliveryStats stats;
    Gate gate;
    const std::vector<Header> expected{media(Video, 1), media(Audio, 2), media(Packed, 3),
                                       media(Video, 4), media(Audio, 5)};
    std::vector<Row> rows;
    size_t delivered = 0;
    {
        Delivery delivery(stats, [&](Packet &packet) {
            const auto index = delivered++;
            CHECK(index < expected.size());
            const auto *buffer = packet.bytes.data();
            if (index == 0) gate.pause();
            CHECK(packet.bytes.data() == buffer);
            verify_payload(packet, expected[index]);
            packet.row.obs_end = now();
            return true;
        }, [&](Packet &packet) { rows.push_back(packet.row); }, [] { CHECK(false); }, 8'000'000'000);

        auto &first = prepare(delivery, expected[0]);
        CHECK(submit(delivery, first));
        gate.wait_until_entered();
        CHECK(submit(delivery, prepare(delivery, expected[1])));
        auto &pending_video = prepare(delivery, expected[2]);
        CHECK(&pending_video != &first && submit(delivery, pending_video));
        auto &third_video = prepare(delivery, expected[3]);
        CHECK(&third_video != &pending_video && &third_video != &first);
        CHECK(stats.completed == 0 && stats.discarded == 0);

        // Hand off the single producer role while the test controls the callback.
        auto producer = std::async(std::launch::async, [&] { return submit(delivery, third_video); });
        eventually([&] { return stats.waits == 1; });
        CHECK(producer.wait_for(0s) == std::future_status::timeout);
        gate.release.set_value();
        CHECK(producer.get());
        CHECK(submit(delivery, prepare(delivery, expected[4])));
        CHECK(delivery.drain());
        CHECK(stats.completed == expected.size() && stats.discarded == 0 && !stats.failed);
        CHECK(stats.wait_ns > 0 && stats.max_wait_ns > 0 && stats.max_wait_ns <= stats.wait_ns);
        CHECK(rows.size() == expected.size() && delivered == expected.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto &row = rows[i];
            CHECK(row.split && row.delivered && row.sequence == expected[i].sequence &&
                  row.timestamp == expected[i].timestamp && row.kind == expected[i].type &&
                  row.body_bytes == expected[i].size);
            CHECK(row.body.end <= row.next);
            if (i == 0) CHECK(row.next <= row.obs_end);
        }
        CHECK(rows[3].backpressure > 0);
    }
    CHECK(media_bytes() == 0);
}

// The full legal 250 ms audio body bypasses the 100 ms target only when there
// is no queued audio. Cancellation unblocks the next producer before OBS returns.
static void cancel_audio_backpressure_and_start_new_session()
{
    DeliveryStats stats;
    Gate gate;
    std::vector<Row> rows;
    unsigned calls = 0;
    {
        Delivery delivery(stats, [&](Packet &packet) {
            CHECK(++calls == 1);
            gate.pause();
            verify_payload(packet, media(Video, 1));
            return true;
        }, [&](Packet &packet) { rows.push_back(packet.row); }, [] { CHECK(false); }, 8'000'000'000);

        CHECK(submit(delivery, prepare(delivery, media(Video, 1))));
        gate.wait_until_entered();
        CHECK(submit(delivery, prepare(delivery, media(Audio, 2, sample_rate / 4))));
        CHECK(submit(delivery, prepare(delivery, media(Video, 3))));
        auto &blocked = prepare(delivery, media(Audio, 4));
        auto producer = std::async(std::launch::async, [&] { return submit(delivery, blocked); });
        eventually([&] { return stats.waits == 1; });
        CHECK(producer.wait_for(0s) == std::future_status::timeout);
        stats.cancel = true;
        CHECK(producer.wait_for(3s) == std::future_status::ready && !producer.get());
        CHECK(stats.completed == 0 && stats.discarded == 1);
        CHECK(delivery.acquire(media(Video, 5), nullptr) == nullptr);
        CHECK(!delivery.drain());
        gate.release.set_value();
    }
    CHECK(calls == 1 && stats.completed == 1 && stats.discarded == 3 && !stats.failed);
    CHECK(rows.size() == 3 && rows[0].sequence == 1 && rows[0].delivered);
    CHECK(rows[1].sequence == 2 && !rows[1].delivered);
    CHECK(rows[2].sequence == 3 && !rows[2].delivered);
    CHECK(media_bytes() == 0 && !stats.since);

    // A fresh session can deliver a maximum-size audio packet intact.
    stats.reset();
    const auto longest = media(Audio, 5, sample_rate / 4);
    unsigned new_calls = 0;
    {
        Delivery delivery(stats, [&](Packet &packet) {
            ++new_calls;
            verify_payload(packet, longest);
            return true;
        }, [](Packet &) {}, [] { CHECK(false); });
        CHECK(submit(delivery, prepare(delivery, longest)));
        CHECK(delivery.drain() && stats.completed == 1 && stats.discarded == 0);
    }
    CHECK(new_calls == 1 && media_bytes() == 0);
}

// Small audio packets reach the slot cap long before the frame budget.
// Releasing the callback permits the reader to acquire a slot again.
static void wait_for_audio_slot()
{
    DeliveryStats stats;
    Gate gate;
    uint64_t next = 1;
    Delivery delivery(stats, [&](Packet &packet) {
        if (next == 1) gate.pause();
        verify_payload(packet, media(Audio, next++, 1));
        return true;
    }, [](Packet &) {}, [] { CHECK(false); }, 8'000'000'000);

    CHECK(submit(delivery, prepare(delivery, media(Audio, 1, 1))));
    gate.wait_until_entered();
    const auto start_bytes = media_bytes();
    for (uint64_t sequence = 2; sequence <= 18; ++sequence)
        CHECK(submit(delivery, prepare(delivery, media(Audio, sequence, 1))));
    CHECK(media_bytes() == start_bytes + 17 * audio_frame);
    auto producer = std::async(std::launch::async, [&] {
        return submit(delivery, prepare(delivery, media(Audio, 19, 1)));
    });
    eventually([&] { return stats.waits == 1; });
    CHECK(producer.wait_for(0s) == std::future_status::timeout);
    gate.release.set_value();
    CHECK(producer.get());
    CHECK(delivery.drain() && stats.completed == 19 && stats.discarded == 0);
    CHECK(media_bytes() == 18 * audio_frame);
}

// Destruction cancels the waiting packet but keeps the active buffer until the
// callback returns. The next session can use the shared stats only after join.
static void join_callback_at_session_boundary()
{
    DeliveryStats stats;
    Gate gate;
    auto delivery = std::make_unique<Delivery>(stats, [&](Packet &packet) {
        CHECK(packet.header.sequence == 1);
        gate.pause();
        verify_payload(packet, media(Video, 1));
        return true;
    }, [](Packet &) {}, [] { CHECK(false); }, 8'000'000'000);
    CHECK(submit(*delivery, prepare(*delivery, media(Video, 1))));
    gate.wait_until_entered();
    CHECK(submit(*delivery, prepare(*delivery, media(Audio, 2))));
    const auto retained = media_bytes();
    auto stop = std::async(std::launch::async, [session = std::move(delivery)]() mutable {
        session.reset();
    });
    eventually([&] { return stats.cancel.load(); });
    CHECK(stop.wait_for(0s) == std::future_status::timeout);
    CHECK(retained > 0 && media_bytes() == retained && stats.completed == 0);
    gate.release.set_value();
    stop.get();
    CHECK(stats.completed == 1 && stats.discarded == 1 && media_bytes() == 0);
}

// A disconnect during a stalled delivery still counts as a failed trial.
static void disconnect_during_stall()
{
    DeliveryStats stats;
    Gate gate;
    std::atomic<int> interrupts{};
    auto pipe = std::make_unique<Delivery>(stats, [&](Packet &) {
        gate.pause();
        return true;
    }, [](Packet &) {}, [&] { ++interrupts; }, 50'000'000);
    CHECK(submit(*pipe, prepare(*pipe, media(Video, 1))));
    gate.wait_until_entered();
    auto stop = std::async(std::launch::async, [d=std::move(pipe)]() mutable { d.reset(); });
    eventually([&] { return stats.cancel && stats.overdue(50'000'000); });
    gate.release.set_value();
    stop.get();
    CHECK(stats.failed && interrupts == 1 && !stats.since);
}

static void track_failed_delivery()
{
    DeliveryStats stats;
    Gate gate;
    std::promise<void> interrupted;
    auto interruption = interrupted.get_future();
    std::vector<Row> rows;
    {
        Delivery delivery(stats, [&](Packet &packet) -> bool {
            CHECK(packet.header.sequence == 1);
            gate.pause();
            throw std::runtime_error("conversion failed");
        }, [&](Packet &packet) { rows.push_back(packet.row); },
        [&] { interrupted.set_value(); }, 8'000'000'000);

        CHECK(submit(delivery, prepare(delivery, media(Video, 1))));
        gate.wait_until_entered();
        CHECK(submit(delivery, prepare(delivery, media(Audio, 2))));
        gate.release.set_value();
        CHECK(interruption.wait_for(3s) == std::future_status::ready);
        CHECK(stats.failed && !delivery.drain());
    }
    CHECK(stats.completed == 0 && stats.discarded == 2 && media_bytes() == 0);
    CHECK(rows.size() == 2 && !rows[0].delivered && !rows[1].delivered);
}

static void time_out_stalled_delivery()
{
    std::atomic<int> interrupted{};
    DeliveryStats stats;
    Gate gate;
    {
        Delivery delivery(stats, [&](Packet &packet) {
            CHECK(packet.header.sequence == 1);
            gate.pause();
            return true;
        }, [](Packet &) {}, [&] { ++interrupted; }, 100'000'000);

        CHECK(delivery.drain() && !stats.since && !stats.overdue(1));
        CHECK(submit(delivery, prepare(delivery, media(Video, 1))));
        gate.wait_until_entered();
        CHECK(submit(delivery, prepare(delivery, media(Video, 2))));
        CHECK(!delivery.drain());
        CHECK(interrupted == 1 && stats.failed && stats.overdue(100'000'000) && stats.completed == 0);
        CHECK(stats.waits >= 1 && stats.wait_ns > 0);
        gate.release.set_value();
    }
    CHECK(stats.completed == 1 && stats.discarded == 1 && !stats.since);
    CHECK(media_bytes() == 0);
}

template<class T>
static bool rejects_resize(MediaBuffer<T> &buffer, size_t elements)
{
    try {
        buffer.resize(elements);
        return false;
    } catch (const std::bad_alloc &) {
        return true;
    }
}

static void count_media_allocations()
{
    static_assert(kMaxMediaBytes < 1'000'000'000);
    CHECK(media_bytes() == 0);
    {
        MediaBuffer<uint8_t> bytes;
        MediaBuffer<uint16_t> words;
        bytes.resize(8);
        words.resize(12);
        CHECK(media_bytes() == 32);
        const auto *storage = words.data();
        words.resize(2);
        CHECK(words.data() == storage && words.size() == 12 && media_bytes() == 32);
        CHECK(rejects_resize(words, std::numeric_limits<size_t>::max()));
        CHECK(words.data() == storage && media_bytes() == 32);
        bytes.resize(16);
        CHECK(media_bytes() == 40);
        words.clear();
        CHECK(!words.data() && words.size() == 0 && media_bytes() == 16);
    }
    CHECK(media_bytes() == 0);

    // Stand in for allocations already held by other sources. Contest the last
    // bytes with two small buffers so testing the cap requires no large malloc.
    g_media_bytes.store(kMaxMediaBytes - 8);
    {
        MediaBuffer<uint8_t> bytes;
        MediaBuffer<uint16_t> words;
        std::promise<void> start;
        auto ready = start.get_future().share();
        auto first = std::async(std::launch::async, [&] {
            ready.wait();
            return !rejects_resize(bytes, 8);
        });
        auto second = std::async(std::launch::async, [&] {
            ready.wait();
            return !rejects_resize(words, 4);
        });
        start.set_value();
        const auto bytes_reserved = first.get();
        const auto words_reserved = second.get();
        CHECK(bytes_reserved != words_reserved && media_bytes() == kMaxMediaBytes);
        CHECK(bytes_reserved ? (bytes.size() == 8 && !words.data())
                             : (words.size() == 4 && !bytes.data()));
    }
    CHECK(media_bytes() == kMaxMediaBytes - 8);
    g_media_bytes.store(0);
}

int main()
{
    split_progress_and_order();
    cancel_audio_backpressure_and_start_new_session();
    wait_for_audio_slot();
    join_callback_at_session_boundary();
    disconnect_during_stall();
    track_failed_delivery();
    time_out_stalled_delivery();
    count_media_allocations();
}
