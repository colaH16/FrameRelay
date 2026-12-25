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
    uint32_t attempts{}, longest_call{};
    uint64_t longest_offset{}, longest_request{};
    int64_t longest_return{};
    bool video{}, detail{};
    int64_t cpu = -1, longest_cpu = -1;
    int longest_before = -1, longest_after = -1;
    bool sample_first{};
    uint64_t sample_wall{};
    int64_t sample_cpu = -1;
    int unread_before = -1, unread_after = -1;
    // The clock samples around the retained longest call.
    uint64_t longest_start{}, longest_end{};
};

struct Row {
    uint64_t stream{}, ordinal{}, media_end{};
    uint32_t kind{}, body_bytes{};
    uint64_t sequence{}, timestamp{};
    Read header, body;
    uint64_t lock_wait{}, lock_hold{}, grow{}, convert{}, obs_begin{}, obs_end{}, next{};
    int rcvbuf = -1, unread = -1;
    bool split{};
    uint8_t qos_requested{}, qos_state{};
    uint64_t queue_wait{}, queue_depth{}, backpressure{}, delivered{};
    // Zero means unknown. The writer stamps session; the cursor sets pid and tid.
    uint64_t session{}, pid{}, tid{};
    // Payload waiting in the Split FIFO right after this packet was queued,
    // excluding the packet in delivery. The rest is cumulative for this
    // recording and connection, so lost rows cannot hide a peak or a wait.
    bool large{};
    uint64_t queued_video{}, queued_audio{}, queued_bytes{};
    uint64_t high_video{}, high_audio{}, high_bytes{};
    uint64_t saturated{}, saturated_ns{}, drains{}, drain_ns{};
};

inline std::string columns()
{
    return "stream\tordinal\tmedia_end\tkind\tsequence\ttimestamp\tbody_bytes\tstart_ns"
           "\theader_ns\tbody_ns\theader_calls\tbody_calls\theader_partial\tbody_partial"
           "\theader_first_end_ns\theader_end_ns\tbody_start_ns\tbody_end_ns"
           "\theader_recv_ns\tbody_recv_ns\theader_max_ns\tbody_max_ns"
           "\theader_eintr\tbody_eintr\tlock_wait_ns\tlock_hold_ns\tgrow_ns\tconvert_ns"
           "\tobs_start_ns\tobs_ns\tread_gap_ns\tpost_obs_ns\trcvbuf_bytes\tunread_bytes\tlost_before"
           "\tsplit\tqueue_wait_ns\tqueue_depth\tbackpressure_ns\tdelivered"
           "\tbody_max_call\tbody_max_offset_bytes\tbody_max_request_bytes\tbody_max_return_bytes"
           "\tbody_sample_call\tbody_sample_recv_ns\tbody_sample_cpu_ns"
           "\tbody_sample_unread_before_bytes\tbody_sample_unread_after_bytes"
           "\tbody_cpu_ns\tbody_detail\tbody_max_cpu_ns"
           "\tbody_max_unread_before_bytes\tbody_max_unread_after_bytes"
           "\ttrace_session\treceiver_pid\treceiver_tid\tbody_max_start_ns\tbody_max_end_ns\tqos_requested\tqos_state"
           "\tlarge_buffers\tqueued_video\tqueued_audio_frames\tqueued_bytes"
           "\thigh_video\thigh_audio_frames\thigh_bytes"
           "\tsaturated_packets\tsaturated_wait_ns\tdrain_waits\tdrain_wait_ns\n";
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
    field(r.next >= b.end ? r.next-b.end : 0, b.end && r.next >= b.end);
    field(r.next >= r.obs_end ? r.next-r.obs_end : 0, r.obs_end && r.next >= r.obs_end);
    field(r.rcvbuf, r.rcvbuf >= 0); field(r.unread, r.unread >= 0);
    field(lost);
    field(r.split); field(r.queue_wait, r.split && (r.delivered || r.queue_wait));
    field(r.queue_depth, r.split && r.queue_depth); field(r.backpressure, r.split);
    field(r.delivered);
    field(b.longest_call, b.longest_call != 0);
    field(b.longest_offset, b.longest_call != 0);
    field(b.longest_request, b.longest_call != 0);
    field(b.longest_return, b.longest_call != 0);
    field(1, b.sample_first && b.attempts);
    field(b.sample_wall, b.sample_first && b.attempts);
    field(b.sample_cpu, b.sample_cpu >= 0);
    field(b.unread_before, b.unread_before >= 0);
    field(b.unread_after, b.unread_after >= 0);
    field(b.cpu, b.video && b.cpu >= 0);
    field(b.detail, b.video);
    field(b.longest_cpu, b.video && b.detail && b.longest_cpu >= 0);
    field(b.longest_before, b.video && b.detail && b.longest_before >= 0);
    field(b.longest_after, b.video && b.longest_after >= 0);
    field(r.session, r.session != 0); field(r.pid, r.pid != 0); field(r.tid, r.tid != 0);
    field(b.longest_start, b.video && b.longest_call != 0);
    field(b.longest_end, b.video && b.longest_call != 0);
    field(r.qos_requested); field(r.qos_state);
    field(r.large);
    const bool queued = r.split && r.queue_depth;
    for (auto n : {r.queued_video, r.queued_audio, r.queued_bytes,
                   r.high_video, r.high_audio, r.high_bytes,
                   r.saturated, r.saturated_ns, r.drains, r.drain_ns})
        field(n, queued);
    s += '\n';
    return s;
}
} // namespace fr::rx
