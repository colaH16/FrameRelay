#pragma once
#include <algorithm>
#include <cstdint>
#include <string>

namespace fr::perf {
// AC-040. Two snapshots from the same socket and media packet only.
// v0 lacks the send-limitation timers. A reset or wrap is not a zero.
struct Snapshot {
    int version=-1;
    uint32_t rtt{}, retrans{}, timeouts{}, rwin{}, cwnd{}, sender{};
    uint64_t age{};
    uint32_t sendWindow{}, inFlight{};
};
struct Delta {
    int version=-1;
    uint32_t retrans{}, timeouts{}, rwin{}, cwnd{}, sender{};
};
constexpr Delta difference(Snapshot a,Snapshot b) noexcept {
    if (a.version!=b.version || a.version<0 || a.version>1 ||
        a.age>b.age || a.retrans>b.retrans || a.timeouts>b.timeouts) return {};
    Delta d{a.version,b.retrans-a.retrans,b.timeouts-a.timeouts};
    if (a.version==1) {
        if (a.rwin>b.rwin || a.cwnd>b.cwnd || a.sender>b.sender) return {};
        d.rwin=b.rwin-a.rwin; d.cwnd=b.cwnd-a.cwnd; d.sender=b.sender-a.sender;
    }
    return d;
}
struct WritePart {
    uint64_t ns{}, calls{}, partial{}, bytes{};
    void wrote(int n,int wanted) noexcept {
        ++calls;
        partial+=n<wanted;
        bytes+=static_cast<uint64_t>(n);
    }
    void merge(const WritePart& other) noexcept {
        ns+=other.ns; calls+=other.calls; partial+=other.partial; bytes+=other.bytes;
    }
};
struct MediaWrites {
    WritePart header,body;
    uint64_t count{}, headerMax{}, bodyMax{}, queryNs{}, v1{}, v0{}, unknown{};
    uint64_t retrans{}, timeouts{}, rwin{}, cwnd{}, sender{}, rttMax{};
    uint64_t worstNs{}, worstBytes{};
    Delta worst{};
    void observe(const WritePart& h,const WritePart& b,Snapshot before,Snapshot after,uint64_t cost) noexcept {
        ++count; header.merge(h); body.merge(b); queryNs+=cost;
        headerMax=(std::max)(headerMax,h.ns); bodyMax=(std::max)(bodyMax,b.ns);
        const auto d=difference(before,after);
        if (d.version<0) ++unknown;
        else {
            if (d.version==1) ++v1; else ++v0;
            rttMax=(std::max)(rttMax,uint64_t(after.rtt));
            retrans+=d.retrans; timeouts+=d.timeouts;
            rwin+=d.rwin; cwnd+=d.cwnd; sender+=d.sender;
        }
        if (count==1 || h.ns+b.ns>worstNs) {
            worstNs=h.ns+b.ns; worstBytes=b.bytes; worst=d;
        }
    }
    void merge(const MediaWrites& o) noexcept {
        if (!o.count) return;
        if (!count || o.worstNs>worstNs) {
            worstNs=o.worstNs; worstBytes=o.worstBytes; worst=o.worst;
        }
        count+=o.count; header.merge(o.header); body.merge(o.body); queryNs+=o.queryNs;
        headerMax=(std::max)(headerMax,o.headerMax); bodyMax=(std::max)(bodyMax,o.bodyMax);
        v1+=o.v1; v0+=o.v0; unknown+=o.unknown;
        retrans+=o.retrans; timeouts+=o.timeouts; rttMax=(std::max)(rttMax,o.rttMax);
        rwin+=o.rwin; cwnd+=o.cwnd; sender+=o.sender;
    }
    template<class Emit> void fields(Emit put) const {
        put("packets",count,true);
        put("header_ns",header.ns,count!=0); put("header_max_ns",headerMax,count!=0);
        put("header_calls",header.calls,true); put("header_partial",header.partial,true);
        put("body_ns",body.ns,count!=0); put("body_max_ns",bodyMax,count!=0);
        put("body_calls",body.calls,true); put("body_partial",body.partial,true);
        put("body_bytes",body.bytes,true); put("query_ns",queryNs,count!=0);
        put("v1",v1,true); put("v0",v0,true); put("unknown",unknown,true);
        put("rtt_max_us",rttMax,v1+v0!=0); put("retrans_bytes",retrans,v1+v0!=0);
        put("timeouts",timeouts,v1+v0!=0);
        put("rwin_ms",rwin,v1!=0); put("cwnd_ms",cwnd,v1!=0); put("sender_ms",sender,v1!=0);
        put("worst_ns",worstNs,count!=0); put("worst_bytes",worstBytes,count!=0);
        put("worst_version",worst.version,worst.version>=0);
        put("worst_retrans_bytes",worst.retrans,worst.version>=0);
        put("worst_timeouts",worst.timeouts,worst.version>=0);
        put("worst_rwin_ms",worst.rwin,worst.version==1);
        put("worst_cwnd_ms",worst.cwnd,worst.version==1);
        put("worst_sender_ms",worst.sender,worst.version==1);
    }
};
} // namespace fr::perf
