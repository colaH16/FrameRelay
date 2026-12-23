// AC-045. Only numeric wire metadata and local measurements cross the queue.
#pragma once
#include "../common/wire.hpp"
#include <chrono>
#include <string>

namespace fr::rx {
inline uint64_t now() noexcept
{
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Read {
    uint64_t start{}, end{}, inside{}, longest{}, first_end{};
    uint32_t calls{}, partial{}, interrupts{};
};

struct Row {
    uint64_t stream{}, ordinal{}, media_end{};
    uint32_t kind{}, body_bytes{};
    uint64_t sequence{}, timestamp{};
    Read header, body;
    uint64_t lock_wait{}, lock_hold{}, grow{}, convert{}, obs_begin{}, obs_end{}, next{};
    int rcvbuf = -1, unread = -1;
};

inline std::string columns()
{
    return "stream\tordinal\tmedia_end\tkind\tsequence\ttimestamp\tbody_bytes\tstart_ns"
           "\theader_ns\tbody_ns\theader_calls\tbody_calls\theader_partial\tbody_partial"
           "\theader_first_end_ns\theader_end_ns\tbody_start_ns\tbody_end_ns"
           "\theader_recv_ns\tbody_recv_ns\theader_max_ns\tbody_max_ns"
           "\theader_eintr\tbody_eintr\tlock_wait_ns\tlock_hold_ns\tgrow_ns\tconvert_ns"
           "\tobs_start_ns\tobs_ns\tread_gap_ns\tpost_obs_ns\trcvbuf_bytes\tunread_bytes\tlost_before\n";
}

inline std::string line(const Row &r, uint64_t lost)
{
    const auto &h = r.header, &b = r.body;
    std::string s = std::to_string(r.stream);
    auto field = [&](auto n, bool known = true) {
        s += '\t';
        if (known) s += std::to_string(n);
    };
    field(r.ordinal); field(r.media_end); field(r.kind); field(r.sequence);
    field(r.timestamp); field(r.body_bytes); field(h.start);
    field(h.end-h.start); field(b.end-b.start); field(h.calls); field(b.calls);
    field(h.partial); field(b.partial); field(h.first_end); field(h.end);
    field(b.start); field(b.end); field(h.inside); field(b.inside);
    field(h.longest); field(b.longest); field(h.interrupts); field(b.interrupts);
    field(r.lock_wait); field(r.lock_hold); field(r.grow); field(r.convert);
    field(r.obs_begin, r.obs_begin != 0);
    field(r.obs_end-r.obs_begin, r.obs_end != 0);
    field(r.next-b.end, r.next != 0);
    field(r.next-r.obs_end, r.obs_end && r.next);
    field(r.rcvbuf, r.rcvbuf >= 0); field(r.unread, r.unread >= 0);
    field(lost);
    s += '\n';
    return s;
}
} // namespace fr::rx
