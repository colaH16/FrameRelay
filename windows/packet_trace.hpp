#pragma once
#include "../common/wire.hpp"
#include "tcp_profile.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>

namespace fr::perf {
// AC-042. Only successful media writes. No frame, device or endpoint data.
struct Packet {
    uint64_t stream{}, ordinal{}, mediaEnd{}, startNs{};
    uint32_t kind{}, bytes{};
    uint64_t sequence{}, timestamp{};
    WritePart header{}, body{};
    Snapshot before{}, after{};
    int sendBuffer=-1;
    uint64_t lostBefore{};
    int requestedBuffer=0, effectiveBuffer=-1, bufferState=0;
    int videoRepeat=-1; // 0 fresh, 1 repeated, negative not applicable.
};

struct MediaCursor {
    uint64_t stream{}, ordinal{}, mediaEnd{};
    int sendBuffer=-1;
    int requestedBuffer=0, effectiveBuffer=-1, bufferState=0;
    Packet complete(const Header& h, uint64_t startNs, WritePart header, WritePart body,
                    Snapshot before, Snapshot after, int videoRepeat=-1) noexcept {
        mediaEnd+=sizeof(Header)+uint64_t{h.size};
        return {stream,++ordinal,mediaEnd,startNs,h.type,h.size,h.sequence,h.timestamp,
                header,body,before,after,sendBuffer,0,
                requestedBuffer,effectiveBuffer,bufferState,videoRepeat};
    }
};

// sndbuf_* are SO_SNDBUF settings: sndbuf_bytes is read at capture start,
// sndbuf_effective_bytes is the validated trial readback, blank if automatic.
// Neither measures queued data. TCP_INFO inflight_* (sent, unacknowledged) and
// sndwnd_* (peer window) are only proxies for send buffer occupancy.
// sndbuf_state: 0 automatic, 1 applied, 2 automatic after a failed trial.
inline std::string packet_header() {
    return "stream\tordinal\tmedia_end\tkind\tsequence\ttimestamp\tbody_bytes\tstart_ns"
           "\theader_ns\tbody_ns\theader_calls\tbody_calls\theader_partial\tbody_partial"
           "\tpair_version\tretrans_bytes\ttimeouts\trwin_ms\tcwnd_ms\tsender_ms"
           "\tsndwnd_before\tsndwnd_after\tinflight_before\tinflight_after\trtt_after_us"
           "\tsndbuf_bytes\tlost_before"
           "\tsndbuf_requested_bytes\tsndbuf_effective_bytes\tsndbuf_state\tvideo_repeat\n";
}

inline std::string packet_line(const Packet& p) {
    std::string line=std::to_string(p.stream);
    auto field=[&](auto n, bool valid=true) {
        line+='\t';
        if (valid) line+=std::to_string(n);
    };
    field(p.ordinal); field(p.mediaEnd); field(p.kind); field(p.sequence);
    field(p.timestamp); field(p.bytes); field(p.startNs);
    field(p.header.ns); field(p.body.ns); field(p.header.calls); field(p.body.calls);
    field(p.header.partial); field(p.body.partial);
    const auto d=difference(p.before,p.after);
    const bool valid=d.version>=0, v1=d.version==1;
    field(d.version,valid); field(d.retrans,valid); field(d.timeouts,valid);
    field(d.rwin,v1); field(d.cwnd,v1); field(d.sender,v1);
    field(p.before.sendWindow,valid); field(p.after.sendWindow,valid);
    field(p.before.inFlight,valid); field(p.after.inFlight,valid); field(p.after.rtt,valid);
    field(p.sendBuffer,p.sendBuffer>=0); field(p.lostBefore);
    field(p.requestedBuffer); field(p.effectiveBuffer,p.effectiveBuffer>=0);
    field(p.bufferState); field(p.videoRepeat,p.videoRepeat>=0);
    line+='\n';
    return line;
}

// One producer for the process, one file worker. Never wait for disk space.
// finish() runs after the sender joins. A missing footer means incomplete output.
template<size_t Capacity>
class PacketQueue {
    static_assert(Capacity>0);
    static constexpr uint64_t closed=uint64_t{1}<<63;
    std::array<Packet,Capacity> slots{};
    std::atomic<uint64_t> published{0}, consumed{0};
    uint64_t pendingLoss{};
public:
    bool push(Packet p) noexcept {
        const auto i=published.load();
        if (i-consumed.load()>=Capacity) {
            ++pendingLoss;
            return false;
        }
        p.lostBefore=std::exchange(pendingLoss,0);
        slots[i%Capacity]=p;
        published.store(i+1);
        published.notify_one();
        return true;
    }
    void finish() noexcept {
        published.fetch_or(closed);
        published.notify_one();
    }
    template<class Output> bool drain(Output write) {
        uint64_t i=0;
        for (;;) {
            const auto end=published.load();
            if (end==i) {
                published.wait(i);
                continue;
            }
            if (end==(closed|i))
                return write("#end\t"+std::to_string(pendingLoss)+"\n");
            std::string lines;
            while (i<(end & ~closed) && lines.size()<65536) {
                lines+=packet_line(slots[i%Capacity]);
                ++i;
            }
            consumed.store(i);
            if (!write(lines)) return false;
        }
    }
};
}
