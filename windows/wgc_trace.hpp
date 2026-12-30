#pragma once
// AC-090..092. Observe existing callbacks and polls. The frame and GPU files
// own the drain results, candidate and job ids. Join by stream/tick/generation,
// never by file order or a presumed one-to-one callback/frame correspondence.
#include "early_window_trace.hpp"
#include "frame_trace.hpp"
#include "window_sample.hpp"
#include <atomic>
#include <memory>
#include <string>

namespace fr::perf {
enum class WgcKind { callback=1, tick };
enum class WgcWait { none, timer, arrival, failed };
enum class EarlyReason {
    no_window=1, due, outside, unregistered, timer, late, prepare, failed
};

struct WgcEvent {
    uint64_t row{}, lost_before{};
    Cell kind=absent, stream=absent, generation=absent, tick=absent;
    Cell callback_qpc_ns=absent, wait_generation=absent, watch=absent;
    Cell wait_result=absent, early_reason=absent;
    Cell early_begin_qpc_ns=absent, early_end_qpc_ns=absent;
    Cell regular_begin_qpc_ns=absent, regular_end_qpc_ns=absent;

    template<class Emit> void fields(Emit put) const {
        put("row",cell(row)); put("lost_before",cell(lost_before));
        put("kind",kind); put("stream",stream); put("generation",generation); put("tick",tick);
        put("callback_qpc_ns",callback_qpc_ns); put("wait_generation",wait_generation);
        put("watch",watch); put("wait_result",wait_result); put("early_reason",early_reason);
        put("early_begin_qpc_ns",early_begin_qpc_ns); put("early_end_qpc_ns",early_end_qpc_ns);
        put("regular_begin_qpc_ns",regular_begin_qpc_ns); put("regular_end_qpc_ns",regular_end_qpc_ns);
    }
};
static_assert(std::is_trivially_copyable_v<WgcEvent>);

inline std::string wgc_header() {
    std::string s;
    WgcEvent{}.fields([&](const char* name,Cell) {
        if (!s.empty()) s+='\t';
        s+=name;
    });
    return s+'\n';
}
inline std::string wgc_line(const WgcEvent& e) {
    std::string s;
    bool first=true;
    e.fields([&](const char*,Cell value) {
        if (!first) s+='\t';
        first=false;
        if (value==unavailable) s+="-1";
        else if (value!=absent) s+=std::to_string(value);
    });
    return s+'\n';
}

// One allocation per writer, shared by all generations. Nothing refers back
// to a writer, capture or file. Producers claim capacity before taking a
// ticket, so a full ring leaves no hole. Only the file worker waits for a
// producer that was interrupted after taking a ticket.
class WgcChannel {
    friend class WgcQueue;
    friend struct WgcObserver;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    static constexpr uint64_t capacity=4096, closed=uint64_t{1}<<63;
    struct Slot {
        WgcEvent event;
        std::atomic<uint64_t> ready{0};
    };
    std::array<Slot,capacity> slots{};
    std::atomic<uint64_t> users{0}, occupied{0}, tickets{0}, published{0};
    std::atomic<uint64_t> missed{0}, dropped{0};

    // No new tickets after finish. If a producer was in flight it closes
    // the ring on exit. Late callbacks can only set the closed bit again.
    void seal() noexcept {
        published.fetch_or(closed);
        published.notify_one();
    }
    void finish() noexcept {
        if (!users.fetch_or(closed)) seal();
    }
    bool insert(const WgcEvent& event) noexcept {
        if (occupied.fetch_add(1)>=capacity) {
            occupied.fetch_sub(1);
            dropped.fetch_add(1);
            missed.fetch_add(1);
            return false;
        }
        const auto ticket=tickets.fetch_add(1);
        auto& slot=slots[ticket%capacity];
        slot.event=event;
        slot.event.lost_before=missed.exchange(0);
        slot.ready.store(ticket+1);
        published.fetch_add(1);
        published.notify_one();
        return true;
    }
    uint64_t available(uint64_t first) noexcept {
        for (;;) {
            const auto end=published.load();
            uint64_t i=first;
            while (i<(end & ~closed) && slots[i%capacity].ready.load()==i+1) ++i;
            if (i!=first || (end&closed)) return i;
            published.wait(end);
        }
    }
    void leave() noexcept {
        if (users.fetch_sub(1)==(closed|1)) seal();
    }
    bool enter() noexcept {
        if (!(users.fetch_add(1)&closed)) return true;
        leave();
        return false;
    }
public:
    bool push(const WgcEvent& event) noexcept {
        if (!enter()) return false;
        const bool stored=insert(event);
        leave();
        return stored;
    }
};

class WgcQueue {
    std::shared_ptr<WgcChannel> state=std::make_shared<WgcChannel>();
public:
    const std::shared_ptr<WgcChannel>& channel() const noexcept { return state; }
    bool push(const WgcEvent& event) noexcept { return state->push(event); }
    void finish() noexcept { state->finish(); }
    template<class Output>
    bool drain(Output write,uint64_t used=0,uint64_t limit=frame_file_limit) {
        uint64_t released=0, lost=0;
        auto format=[&](uint64_t i) {
            auto& row=state->slots[i%WgcChannel::capacity].event;
            lost+=row.lost_before;
            row.row=i+1+lost;
            return wgc_line(row);
        };
        auto release=[&](uint64_t i) {
            state->occupied.fetch_sub(i-released);
            released=i;
        };
        return drain_trace(write,used,limit,[&](uint64_t i){ return state->available(i); },
                           format,release,[&]{ return state->dropped.load(); });
    }
};

// Immutable after registration. Save entry time first, but publish only
// after the original arrival count and event notification are complete.
struct WgcObserver {
    std::shared_ptr<WgcChannel> channel;
    Cell stream=absent, generation=absent;
    template<class Clock,class Notify>
    void arrived(Clock now,Notify notify) const noexcept {
        if (!channel || !channel->enter()) {
            notify();
            return;
        }
        const auto at=now();
        notify();
        WgcEvent e;
        e.kind=cell(WgcKind::callback);
        e.stream=stream;
        e.generation=generation;
        e.callback_qpc_ns=cell(at);
        channel->insert(e);
        channel->leave();
    }
};

inline thread_local WgcEvent* wgc_active=nullptr;

// Nested inside FrameScope, including on an exceptional exit.
class WgcScope {
    WgcChannel& channel;
    const FrameTick& frame;
    WgcEvent row;
public:
    WgcScope(WgcChannel& output,const FrameTick& tick,uint64_t previous) noexcept
        : channel(output),frame(tick) {
        row.kind=cell(WgcKind::tick);
        row.stream=tick.stream;
        if (previous) row.wait_generation=cell(previous);
        row.watch=0;
        row.wait_result=cell(WgcWait::none);
        row.early_reason=cell(previous ? EarlyReason::due : EarlyReason::no_window);
        wgc_active=&row;
    }
    WgcScope(const WgcScope&)=delete;
    WgcScope& operator=(const WgcScope&)=delete;
    ~WgcScope() {
        wgc_active=nullptr;
        row.tick=frame.tick;
        row.generation=frame.generation;
        if (row.generation!=absent || row.wait_generation!=absent) channel.push(row);
    }
};

// Time the existing drain only. A failed read leaves the end blank.
template<class Clock,class Drain>
void observe_drain(bool early,Clock now,Drain drain) {
    auto* row=wgc_active;
    if (row) (early ? row->early_begin_qpc_ns : row->regular_begin_qpc_ns)=cell(now());
    drain();
    if (row) (early ? row->early_end_qpc_ns : row->regular_end_qpc_ns)=cell(now());
}

// Called for the first wait only. The returned handle wins, even if the
// event is set as the timer fires. Failure propagates to the original caller.
template<class Wait>
bool observe_wait(WgcEvent* row,bool watched,Wait wait) {
    if (row) {
        row->watch=watched;
        row->wait_result=cell(WgcWait::failed);
    }
    const bool signalled=wait();
    if (row) row->wait_result=cell(signalled ? WgcWait::arrival : WgcWait::timer);
    return signalled;
}

// The sender's final wait, also exercised with a fake timer in AC-091.
// A notification is a hint. Never wait a second time for the event.
template<class Driver,class Clock,class Wait,class Prepared>
void wait_for_tick(Driver* window,uint64_t t,uint64_t deadline,Clock now,Wait wait,Prepared prepared) {
    // Build 38. An early window uses the same codes without a WGC trace. Tell it
    // before the preparation, whose failure closes that window.
    auto* observed=early_window_active && early_window_active->awaits_next() ? early_window_active : nullptr;
    if (observed) observed->waited(cell(WgcWait::none),cell(EarlyReason::due));
    if (t>=deadline) return;
    const bool eligible=window && capture::can_prepare(t,deadline);
    auto arrival=eligible ? window->arrival_event() : nullptr;
    WgcEvent local;
    local.wait_result=cell(WgcWait::none);
    auto* row=wgc_active ? wgc_active : observed ? &local : nullptr;
    auto tell=[&] { if (observed) observed->waited(row->wait_result,row->early_reason); };
    if (observed) observed->waited(cell(WgcWait::failed),cell(EarlyReason::failed)); // If the wait throws.
    if (row) row->early_reason=cell(EarlyReason::failed);
    if (!wait(deadline,arrival,row)) {
        if (row) row->early_reason=cell(!window ? EarlyReason::no_window :
            row->wait_result==cell(WgcWait::none) ? EarlyReason::due :
            !eligible ? EarlyReason::outside : !arrival ? EarlyReason::unregistered : EarlyReason::timer);
        tell();
        return;
    }
    const auto early=now();
    const bool prepare=capture::can_prepare(early,deadline);
    if (row) row->early_reason=cell(prepare ? EarlyReason::prepare : EarlyReason::late);
    tell();
    if (prepare) {
        window->prepare_window();
        prepared(early);
    }
    wait(deadline,nullptr,nullptr);
}
} // namespace fr::perf
