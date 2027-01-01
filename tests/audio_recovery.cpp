// AC-174 and AC-176. Drives the production recovery schedule and the queue between
// the audio worker and the server without Windows or a playback device.
#include "../windows/audio_recovery.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)

using namespace audio_recovery;

namespace {
Chunk chunk(uint64_t stamp, std::size_t frames = 480, uint32_t channels = 2)
{
    return {std::vector<float>(frames * channels), stamp, channels};
}

void identity()
{
    const Endpoint a{L"a", {1, 2}};
    CHECK(!moved(a, a));
    const Endpoint missing{L"", {}, {}, true};
    CHECK(!changed_retry(missing, missing) && !changed_retry(a, {}));
    CHECK(changed_retry(a, missing) && changed_retry(missing, a));
    CHECK(changed_retry(a, {L"b",{1,2}}) && !changed_retry(a, a));
    CHECK(refresh_mix(2,2,2,1) && refresh_mix(2,2,3,1));
    CHECK(refresh_mix(2,3,3,3) && !refresh_mix(3,3,3,3));
    CHECK(moved(a, {L"b", {1, 2}})); // Same mix on another device.
    CHECK(moved(a, {L"a", {1, 3}})); // Same device with another mix.
    CHECK(moved(a, {L"b", {}}));
    CHECK(!moved(a, {L"a", {}}));    // A failed lookup is no evidence.
    CHECK(!moved(a, {}));
    CHECK(moved(a, {L"", {}, {}, true}));
    CHECK(moved({L"a",{1},{16}}, {L"a",{1},{24}}));
    CHECK(!moved({L"a",{1},{24}}, {L"a",{1},{}}));
}

void generations()
{
    static_assert(static_cast<uint32_t>(State::Opening) == 0 && static_cast<uint32_t>(State::Ready) == 1 &&
                  static_cast<uint32_t>(State::Unavailable) == 2 &&
                  static_cast<uint32_t>(State::Unsupported) == 3 && static_cast<uint32_t>(State::Error) == 4);
    Queue queue;
    Chunk out;
    auto active = queue.generation();
    CHECK(queue.state() == State::Opening && queue.channels() == 0 && !queue.next(out));
    CHECK(queue.publish(active, State::Ready, 8));
    CHECK(queue.channels() == 8);
    CHECK(queue.push(active, chunk(1, 480, 8)) && queue.push(active, chunk(2, 480, 8)));
    uint32_t epoch=0;
    CHECK(queue.next(out, &epoch) && epoch==queue.status().epoch && out.timestamp_ns == 1 && out.channels == 8 && out.samples.size() == 3840);

    // A restart hides the old stream at once, and its late results stay hidden.
    queue.restart();
    CHECK(queue.status().epoch!=epoch);
    CHECK(queue.state() == State::Opening && queue.channels() == 0 && !queue.next(out));
    CHECK(!queue.push(active, chunk(3)));
    CHECK(!queue.publish(active, State::Error) && !queue.publish(active, State::Ready, 2));
    CHECK(queue.state() == State::Opening && !queue.next(out));

    // An automatic reopen must not swallow that request.
    const auto stale = active;
    CHECK(!queue.renew(active) && active == stale);
    active = queue.generation();
    CHECK(queue.publish(active, State::Ready, 2) && queue.push(active, chunk(4)));
    const auto before = active;
    CHECK(queue.renew(active) && active != before && active == queue.generation());
    CHECK(queue.state() == State::Opening && queue.channels() == 0 && !queue.next(out));
    for (const auto state : {State::Unavailable, State::Unsupported, State::Error}) {
        CHECK(queue.publish(active, state, 6));
        CHECK(queue.state() == state && queue.channels() == 0);
    }
}

void bounds()
{
    Queue queue;
    Chunk out;
    const auto active = queue.generation();
    for (uint64_t i = 1; i <= 60; ++i) CHECK(queue.push(active, chunk(i)));
    std::size_t frames = 0;
    uint64_t first = 0, last = 0;
    while (queue.next(out)) {
        if (!first) first = out.timestamp_ns;
        else CHECK(out.timestamp_ns == last + 1);
        last = out.timestamp_ns;
        frames += out.samples.size() / out.channels;
    }
    CHECK(frames == Queue::max_frames && first == 11 && last == 60);

    // The largest accepted packet fits, and tiny ones are bounded by count.
    CHECK(queue.push(active, chunk(1, 12000, 8)) && queue.next(out) && out.samples.size() == 96000);
    for (std::size_t i = 0; i < Queue::max_chunks + 5; ++i) CHECK(queue.push(active, chunk(i, 1)));
    std::size_t count = 0;
    while (queue.next(out)) ++count;
    CHECK(count == Queue::max_chunks && out.timestamp_ns == Queue::max_chunks + 4);
    CHECK(queue.push(active, {}) && queue.push(active, chunk(1, Queue::max_frames + 1)));
    CHECK(!queue.next(out));
}

void notifications()
{
    Schedule s;
    s.reset(1000);
    CHECK(s.should_open(1000) && s.wait(1000) == 0);
    s.opened(1000);
    // Long silence only leads to comparisons, never to another open.
    for (uint64_t t = 3000; t < 600000; t += Schedule::check_ms) {
        CHECK(!s.should_open(t) && !s.should_check(t - 1) && s.should_check(t));
        s.checked(t);
    }
    // A burst is merged, but cannot postpone its own deadline.
    s.opened(600000);
    for (uint64_t t = 600100; t < 600350; t += 10) s.changed(t);
    CHECK(!s.should_check(600349) && s.should_check(600350) && !s.should_open(600350));
    CHECK(s.wait(600100) == 250);
    // The comparison found another endpoint.
    s.reset(600350);
    CHECK(s.should_open(600350));
}

void retries()
{
    Schedule s;
    s.reset(0);
    uint64_t now = 0;
    for (const uint64_t delay : {1000, 2000, 5000, 5000}) {
        s.failed(now);
        CHECK(!s.should_open(now + delay - 1) && s.should_open(now + delay));
        // A missed notification is found by the check before a long retry.
        CHECK(s.should_check(now + Schedule::check_ms));
        now += delay;
    }
    // A notification brings a long retry forward and restarts the intervals.
    s.failed(now);
    s.changed(now + 100);
    CHECK(!s.should_open(now + 349) && s.should_open(now + 350));
    now += 350;
    s.failed(now);
    CHECK(s.should_open(now + 1000));
    // It never delays an attempt that is due earlier.
    s.changed(now + 900);
    CHECK(s.should_open(now + 1000));

    // One quick attempt after a loss. A flapping device then backs off.
    now += 10000;
    s.reset(now);
    s.opened(now);
    CHECK(!s.lost(now + 10));
    CHECK(!s.should_open(now + 259) && s.should_open(now + 260));
    for (const uint64_t delay : {1000, 2000, 5000, 5000}) {
        s.opened(now);
        CHECK(s.lost(now));
        CHECK(!s.should_open(now + delay - 1) && s.should_open(now + delay));
        now += delay;
    }
    // A settled stream earns the quick attempt back.
    s.opened(now);
    now += Schedule::settled_ms;
    CHECK(!s.lost(now) && s.should_open(now + Schedule::coalesce_ms));
    // A manual request ignores any remaining wait.
    s.failed(now);
    s.reset(now + 1);
    CHECK(s.should_open(now + 1));
}

// Nothing produced before a restart may be observed after it returns.
void concurrency()
{
    Queue queue;
    std::atomic<bool> stop{false};
    std::thread worker([&] {
        auto active = queue.generation();
        for (unsigned i = 0; !stop; ++i) {
            if (const auto wanted = queue.generation(); wanted != active) active = wanted;
            queue.publish(active, State::Ready, 2);
            queue.push(active, chunk(active, 16));
            if (i % 7 == 0) queue.renew(active);
        }
    });
    for (int i = 0; i < 2000; ++i) {
        queue.restart();
        const auto oldest = queue.generation();
        Chunk out;
        for (int reads = 0; reads < 8; ++reads)
            if (queue.next(out)) CHECK(out.timestamp_ns >= oldest);
        std::this_thread::yield();
    }
    stop = true;
    worker.join();
}
} // namespace

int main()
{
    identity();
    generations();
    bounds();
    notifications();
    retries();
    concurrency();
    std::cout << "audio recovery passed\n";
}
