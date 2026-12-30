#pragma once
// Build 38. AC-137..140. Opt-in numeric trace of the time from one early WGC
// submission to the end of the second regular poll after it. Portable. It only
// observes polls, waits and callbacks that happen anyway and never causes one.
// No window, process, device or endpoint identifiers, no pixels and no text.
#include "frame_trace.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace fr::perf {
inline constexpr std::size_t early_window_callbacks=8; // Times kept per window.
inline constexpr uint64_t early_window_rows=256;       // Per process run.
inline constexpr uint64_t early_window_file_limit=1024*1024;

// Callback times of the window that is currently open, if any. It belongs to
// the callback state of one capture session, so a late callback of an older
// session can never reach a newer one. The sender opens and closes windows.
// Callbacks never wait for the sender and the sender never waits for them.
//
// state holds the window number and the number of callbacks that entered it,
// zero while closed. An unused time slot holds a marker with the number of its
// window. A callback stores its time only by replacing the marker of the
// window it entered. If that window is gone the time is dropped, and the
// sender has already counted the callback as missing.
class EarlyArrivals {
    static constexpr uint64_t marker=uint64_t{1}<<63, counts=0xffff;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    std::atomic<uint64_t> state{0}, omitted{0};
    std::array<std::atomic<uint64_t>,early_window_callbacks> times{};
    uint64_t last=0; // Sender only.

    // Adds one to a counter tagged with its window. False without that window.
    static bool count(std::atomic<uint64_t>& counter,uint64_t window) noexcept {
        auto value=counter.load();
        while (value>>16==window && (value&counts)!=counts)
            if (counter.compare_exchange_weak(value,value+1)) return true;
        return false;
    }
public:
    struct Entry { uint64_t window{}, at{}; };
    struct Result {
        uint64_t entered{}, missing{}, omitted{};
        std::size_t stored{};
        std::array<uint64_t,early_window_callbacks> times{};
    };

    // Callback, first thing. Reads the clock only while a window is open.
    template<class Clock> Entry enter(Clock now) noexcept {
        const auto window=state.load()>>16;
        if (!window || !count(state,window)) return {};
        return {window,now() & ~marker};
    }
    // Callback, after the original notification is complete.
    void record(const Entry& entry) noexcept {
        if (!entry.window) return;
        const auto mine=marker|entry.window;
        for (auto& slot:times) {
            auto value=slot.load();
            if (value==mine && slot.compare_exchange_strong(value,entry.at)) return;
            if ((value&marker) && value!=mine) return; // A newer window.
        }
        count(omitted,entry.window);
    }
    template<class Clock,class Notify> void arrived(Clock now,Notify notify) noexcept {
        const auto entry=enter(now);
        notify();
        record(entry);
    }

    // Sender. Publishes the window last, so read the start time after this.
    void open() noexcept {
        ++last;
        for (auto& slot:times) slot.store(marker|last);
        omitted.store(last<<16);
        state.store(last<<16);
    }
    // Sender. Read the end time before this. A callback still between enter()
    // and record() is missing.
    Result close() noexcept {
        Result r;
        const auto value=state.exchange(0);
        if (!value) return r;
        r.entered=value&counts;
        for (const auto& slot:times) {
            const auto at=slot.load();
            if (!(at&marker)) r.times[r.stored++]=at;
        }
        r.omitted=omitted.load()&counts;
        const auto known=r.stored+r.omitted;
        r.missing=r.entered>known ? r.entered-known : 0;
        if (r.entered==counts && !r.missing) r.missing=1; // The counter was full.
        return r;
    }
};

enum class EarlyWindowEnd {
    completed=1,
    submit_failed,  // The early submission itself failed.
    poll_failed,    // One of the observed polls failed.
    capture_closed, // The capture session or generation ended.
    stopped         // The media stream ended, or a later window replaced it.
};
// Whether a first frame's time came from the regular measurement of a selected
// frame or from the additional property read of a frame about to be replaced.
enum class StampFrom { selected=1, property };

// SystemRelativeTime in 100 ns units to ns. A measured zero stays zero.
constexpr Cell stamp_cell(int64_t raw) noexcept {
    return raw<0 || raw>INT64_MAX/100 ? unavailable : raw*100;
}

// state follows DrainState and is blank if the poll did not take place.
struct EarlyWindowPoll {
    Cell tick=absent, state=absent, begin=absent, end=absent;
    Cell first=absent, last=absent, count=absent, limit=absent, choice=absent;
    template<class Emit> void fields(const char* prefix,Emit put) const {
        put(prefix,"tick",tick); put(prefix,"state",state);
        put(prefix,"begin_qpc_ns",begin); put(prefix,"end_qpc_ns",end);
        put(prefix,"first_id",first); put(prefix,"last_id",last);
        put(prefix,"dequeued",count); put(prefix,"limit",limit);
        put(prefix,"choice_id",choice);
    }
};

struct EarlyWindowRow {
    uint64_t row{}, lost_before{};
    Cell stream=absent, generation=absent, submit_tick=absent, end_reason=absent;
    Cell begin=absent, submit_end=absent, close=absent;
    Cell source=absent, source_stamp=absent;
    // The regular poll of the tick that waited, then both polls of the next.
    std::array<EarlyWindowPoll,3> polls{};
    Cell wait_result=absent, wait_reason=absent; // Of the second tick.
    Cell first=absent, first_poll=absent, first_stamp=absent, first_from=absent;
    std::array<Cell,2> selected{absent,absent}, selected_stamp{absent,absent};
    Cell entered=absent, missing=absent, omitted=absent;
    std::array<Cell,early_window_callbacks> callbacks{
        absent,absent,absent,absent,absent,absent,absent,absent};

    template<class Emit> void fields(Emit put) const {
        put("","row",cell(row)); put("","lost_before",cell(lost_before));
        put("","stream",stream); put("","generation",generation);
        put("","submit_tick",submit_tick); put("","end_reason",end_reason);
        put("","begin_qpc_ns",begin); put("","submit_end_qpc_ns",submit_end);
        put("","close_qpc_ns",close);
        put("","source_id",source); put("","source_stamp_ns",source_stamp);
        polls[0].fields("t_",put);
        put("","next_wait_result",wait_result); put("","next_early_reason",wait_reason);
        polls[1].fields("next_early_",put);
        polls[2].fields("next_",put);
        put("","first_id",first); put("","first_poll",first_poll);
        put("","first_stamp_ns",first_stamp); put("","first_stamp_from",first_from);
        put("","t_selected_id",selected[0]); put("","t_selected_stamp_ns",selected_stamp[0]);
        put("","next_selected_id",selected[1]); put("","next_selected_stamp_ns",selected_stamp[1]);
        put("","callbacks",entered); put("","callbacks_missing",missing);
        put("","callbacks_omitted",omitted);
        put("","callback1_qpc_ns",callbacks[0]); put("","callback2_qpc_ns",callbacks[1]);
        put("","callback3_qpc_ns",callbacks[2]); put("","callback4_qpc_ns",callbacks[3]);
        put("","callback5_qpc_ns",callbacks[4]); put("","callback6_qpc_ns",callbacks[5]);
        put("","callback7_qpc_ns",callbacks[6]); put("","callback8_qpc_ns",callbacks[7]);
    }
};
static_assert(std::is_trivially_copyable_v<EarlyWindowRow>);

inline std::string early_window_header() {
    std::string s;
    EarlyWindowRow{}.fields([&](const char* prefix,const char* name,Cell) {
        if (!s.empty()) s+='\t';
        s+=prefix; s+=name;
    });
    return s+'\n';
}
inline std::string early_window_line(const EarlyWindowRow& row) {
    std::string s;
    bool first=true;
    row.fields([&](const char*,const char*,Cell value) {
        if (!first) s+='\t';
        first=false;
        if (value==unavailable) s+="-1";
        else if (value!=absent) s+=std::to_string(value);
    });
    return s+'\n';
}

// One sender, one file worker. There is room for every row of a run, so a row
// that was claimed is never lost here. Later windows are counted only.
class EarlyWindowQueue {
    static constexpr uint64_t closed=uint64_t{1}<<63;
    std::array<EarlyWindowRow,early_window_rows> rows{};
    std::atomic<uint64_t> published{0};
    uint64_t claimed=0, refused=0; // Sender only until finish().
public:
    // Before a window opens. Each success needs exactly one push().
    bool claim() noexcept {
        if (claimed<rows.size()) { ++claimed; return true; }
        ++refused;
        return false;
    }
    void push(const EarlyWindowRow& row) noexcept {
        const auto i=published.load();
        if (i>=rows.size()) return;
        auto& slot=rows[static_cast<std::size_t>(i)];
        slot=row;
        slot.row=i+1;
        slot.lost_before=0;
        published.store(i+1);
        published.notify_one();
    }
    void finish() noexcept {
        published.fetch_or(closed);
        published.notify_one();
    }
    template<class Output>
    bool drain(Output write,uint64_t used=0,uint64_t limit=early_window_file_limit) {
        auto available=[&](uint64_t i) {
            auto end=published.load();
            while (end==i) {
                published.wait(i);
                end=published.load();
            }
            return end & ~closed;
        };
        return drain_trace(write,used,limit,available,
            [&](uint64_t i) { return early_window_line(rows[static_cast<std::size_t>(i)]); },
            [](uint64_t) {},[&] { return refused; },[&] { return refused!=0; });
    }
};

class EarlyWindow;
// Bound to the sender thread for one media stream, like frame_active.
inline thread_local EarlyWindow* early_window_active=nullptr;

// Sender thread only. Follows at most one window. Without an open window every
// call does nothing, so callers need no conditions of their own.
class EarlyWindow {
    using Clock=uint64_t (*)();
    EarlyWindowQueue& queue;
    Clock now;
    EarlyWindowRow row{};
    EarlyArrivals* arrivals=nullptr;
    EarlyWindowPoll* poll=nullptr;
    Cell* stamp=nullptr;
    bool active=false;
    unsigned regulars=0; // Regular polls completed.

    void collect(uint64_t at) noexcept {
        if (row.close!=absent) return;
        row.close=cell(at);
        if (!arrivals) {
            row.entered=unavailable;
            return;
        }
        const auto r=arrivals->close();
        arrivals=nullptr;
        row.entered=cell(r.entered);
        row.missing=cell(r.missing);
        row.omitted=cell(r.omitted);
        for (std::size_t i=0;i<r.stored;++i) row.callbacks[i]=cell(r.times[i]);
    }
    void publish(EarlyWindowEnd why) noexcept {
        active=false;
        poll=nullptr;
        stamp=nullptr;
        row.end_reason=cell(why);
        queue.push(row);
    }
public:
    EarlyWindow(EarlyWindowQueue& output,Clock clock) noexcept : queue(output),now(clock) {
        early_window_active=this;
    }
    EarlyWindow(const EarlyWindow&)=delete;
    EarlyWindow& operator=(const EarlyWindow&)=delete;
    ~EarlyWindow() {
        close(EarlyWindowEnd::stopped);
        early_window_active=nullptr;
    }
    bool is_open() const noexcept { return active; }

    // The early submission is decided and has not started. source stays valid
    // until close() or release().
    void begin(EarlyArrivals* source,uint64_t generation) noexcept {
        close(EarlyWindowEnd::stopped);
        if (!queue.claim()) return;
        row={};
        if (frame_active) {
            row.stream=frame_active->stream;
            row.submit_tick=frame_active->expected;
        }
        row.generation=cell(generation);
        arrivals=source;
        active=true;
        regulars=0;
        if (arrivals) arrivals->open();
        row.begin=cell(now());
    }
    // The candidate left the pool holder. id is 0 if there was none.
    void taken(uint64_t id) noexcept {
        if (!active) return;
        const bool before=row.submit_end==absent;
        if (!before && !regulars) return;
        const auto i=regulars>1 ? std::size_t{1} : std::size_t{0};
        (before ? row.source : row.selected[i])=cell(id);
        auto& time=before ? row.source_stamp : row.selected_stamp[i];
        if (id) time=unavailable; // Until stamped() follows.
        stamp=id ? &time : nullptr;
    }
    // The time that the sender measures for every selected frame.
    void stamped(int64_t raw) noexcept { if (stamp) *stamp=stamp_cell(raw); }
    void submitted() noexcept { if (active) row.submit_end=cell(now()); stamp=nullptr; }

    // Only the wait before the second tick matters. Results as in the WGC trace.
    bool awaits_next() const noexcept { return active && regulars==1; }
    void waited(Cell result,Cell reason) noexcept {
        if (!awaits_next()) return;
        row.wait_result=result;
        row.wait_reason=reason;
    }

    // A poll counts as failed until end_poll().
    void begin_poll(bool early,uint64_t generation) noexcept {
        if (!active) return;
        if (row.generation!=cell(generation)) { close(EarlyWindowEnd::capture_closed); return; }
        if (early && regulars!=1) return;
        poll=&row.polls[early ? 1 : regulars ? 2 : 0];
        if (frame_active) poll->tick=early ? frame_active->expected : frame_active->tick;
        poll->state=cell(DrainState::failed);
        poll->count=0;
    }
    void start_poll() noexcept { if (poll) poll->begin=cell(now()); }
    // held is the candidate about to be replaced. Only the first frame of the
    // window can need read(), and only if its time was not measured before.
    template<class Read> void replacing(uint64_t held,Read read) noexcept {
        if (!poll || !held || row.first!=cell(held) || row.first_stamp!=absent) return;
        row.first_stamp=stamp_cell(read());
        row.first_from=cell(StampFrom::property);
    }
    void dequeued(uint64_t id) noexcept {
        if (!poll) return;
        if (!poll->count++) poll->first=cell(id);
        poll->last=cell(id);
        if (row.first!=absent) return;
        row.first=cell(id);
        row.first_poll=cell(static_cast<uint64_t>(poll-row.polls.data())+1);
    }
    void end_poll(uint64_t held,bool limit) noexcept {
        if (!poll) return;
        const auto at=now();
        const bool regular=poll!=&row.polls[1];
        poll->end=cell(at);
        poll->state=cell(DrainState::completed);
        poll->choice=cell(held);
        poll->limit=limit;
        poll=nullptr;
        if (regular && ++regulars==2) collect(at);
    }
    bool polling() const noexcept { return poll!=nullptr; }
    // The regular tick has taken its candidate and measured it.
    void settled() noexcept {
        if (!active || !regulars) return;
        const auto i=regulars>1 ? std::size_t{1} : std::size_t{0};
        if (stamp && row.first==row.selected[i] && row.first_stamp==absent) {
            row.first_stamp=row.selected_stamp[i];
            row.first_from=cell(StampFrom::selected);
        }
        stamp=nullptr;
        if (regulars==2) publish(EarlyWindowEnd::completed);
    }

    void close(EarlyWindowEnd why) noexcept {
        if (!active) return;
        collect(now());
        publish(why);
    }
    // Before the owner of source goes away. Other sessions are not affected.
    void release(const EarlyArrivals* source) noexcept {
        if (active && (!arrivals || arrivals==source)) close(EarlyWindowEnd::capture_closed);
    }
};

// One existing drain. Leaving early means that it failed.
class EarlyPoll {
    EarlyWindow* window;
public:
    EarlyPoll(bool early,uint64_t generation) noexcept : window(early_window_active) {
        if (window) window->begin_poll(early,generation);
    }
    EarlyPoll(const EarlyPoll&)=delete;
    EarlyPoll& operator=(const EarlyPoll&)=delete;
    ~EarlyPoll() {
        if (window && window->polling()) window->close(EarlyWindowEnd::poll_failed);
    }
    void begin() noexcept { if (window) window->start_poll(); }
    template<class Read> void replacing(uint64_t held,Read read) noexcept {
        if (window) window->replacing(held,read);
    }
    void dequeued(uint64_t id) noexcept { if (window) window->dequeued(id); }
    void end(uint64_t held,bool limit) noexcept { if (window) window->end_poll(held,limit); }
};
} // namespace fr::perf
