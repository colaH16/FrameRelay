#pragma once
// AC-076..079. Opt-in numeric trace with one row per executed video tick.
// Portable. The capture thread only fills a fixed row. Formatting and file
// writes happen on a separate worker. No window, process, device or endpoint
// identifiers, no pixels and no text.
#include "early_submit.hpp"
#include "profile.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace fr::perf {
// Blank in the file means not applicable, -1 unavailable, 0 a measured zero.
// The signed columns late_ns, selected_schedule_ns and selected_age_ns are
// never "unavailable". They are blank and selected_state says why. The same
// holds for retry_slack_ns and second_slack_ns, each blank without its check.
using Cell=int64_t;
inline constexpr Cell absent=INT64_MIN, unavailable=INT64_MIN+1;
constexpr Cell cell(uint64_t n) noexcept { return static_cast<Cell>(n); }
template<class E> requires std::is_enum_v<E>
constexpr Cell cell(E e) noexcept { return static_cast<Cell>(e); }

enum class FrameMode { none, dxgi, wgc, probe_none, probe_wgc };
enum class FrameOutcome {
    fresh=1, repeat, synthetic, waiting, blocked, reconfigure, reset,
    aborted, partial_write, write_failed, capture_failed
};
// Last step entered. A finished iteration ends with complete.
enum class FrameStage {
    wait=1, checks, capture, audio, retry, source_check, video_write, report, complete
};
enum class DrainState { completed=1, failed };
enum class StampState { valid=1, zero, future, unknown };
enum class MapResult { no_eligible=1, busy, skipped, success, error };

constexpr Cell retry_cell(readback::Outcome outcome) noexcept {
    using readback::Outcome;
    switch (outcome) {
    case Outcome::no_prior: return cell(MapResult::no_eligible);
    case Outcome::busy: return cell(MapResult::busy);
    case Outcome::deadline: return cell(MapResult::skipped);
    case Outcome::success: return cell(MapResult::success);
    case Outcome::error: return cell(MapResult::error);
    default: return absent; // A fresh normal pass, or nothing to retry.
    }
}

// One drain of the frame pool. Ids count from 1 per generation, 0 means none.
// Dequeued ids are the contiguous range first..last. Everything held or
// dequeued except choice was replaced.
struct FrameDrain {
    Cell state=absent, generation=absent, notifications=absent, held_before=absent;
    Cell first=absent, last=absent, count=absent, replaced=absent, limit=absent, choice=absent;
    template<class Emit> void fields(const char* prefix, Emit put) const {
        put(prefix,"state",state); put(prefix,"generation",generation);
        put(prefix,"notifications",notifications); put(prefix,"held_before",held_before);
        put(prefix,"first_id",first); put(prefix,"last_id",last);
        put(prefix,"dequeued",count); put(prefix,"replaced",replaced);
        put(prefix,"limit",limit); put(prefix,"choice_id",choice);
    }
};

// The existing profile stages, reduced to what one tick added.
struct FrameTimes {
    struct Part { uint64_t count{}, total{}; };
    std::array<Part,15> parts{};
    template<class Emit> static void stages(const Bucket& b, Emit emit) {
        emit("timer_wait_ns",b.sleep); emit("wake_late_ns",b.wake_late);
        emit("control_ns",b.control); emit("prepare_ns",b.prepare);
        emit("held_ns",b.held); emit("acquire_ns",b.acquire);
        emit("submit_ns",b.submit); emit("map_ns",b.map);
        emit("memcpy_ns",b.memcpy_time); emit("video_poll_ns",b.video_poll);
        emit("audio_ns",b.audio); emit("audio_read_ns",b.audio_read);
        emit("audio_send_ns",b.audio_send); emit("retry_ns",b.retry.time);
        emit("video_send_ns",b.send);
    }
    static FrameTimes of(const Bucket& b) noexcept {
        FrameTimes t;
        std::size_t i=0;
        stages(b,[&](const char*,const Duration& d) { t.parts[i++]={d.count,d.total}; });
        return t;
    }
    FrameTimes since(const FrameTimes& before) const noexcept {
        auto t=*this;
        for (std::size_t i=0;i<parts.size();++i) {
            t.parts[i].count-=before.parts[i].count;
            t.parts[i].total-=before.parts[i].total;
        }
        return t;
    }
};

struct FrameTick {
    uint64_t row{}, lost_before{}; // Set by the queue. A gap in row is log loss.
    Cell stream=absent, fps=absent, expected=absent, tick=absent;
    Cell due=absent, slot=absent, actual=absent, skipped=absent;
    Cell mode=absent, outcome=absent, stage=cell(FrameStage::wait);
    // The early drain can belong to a previous target. Never assume that its
    // generation equals the one used by the rest of the row.
    FrameDrain early, regular;
    Cell generation=absent, selected_state=absent, selected_stamp=absent, selected_age=absent;
    Cell pending_before=absent, dirty_before=absent, copied=absent, overwritten=absent;
    Cell submitted=absent, first_result=absent, first_maps=absent;
    Cell pending_normal=absent, dirty_after=absent;
    Cell retry_active=absent, retry_result=absent, retry_maps=absent, pending_end=absent;
    Cell collected=absent, discarded=absent;
    std::array<Cell,3> discards{absent,absent,absent};
    Cell image=absent, invalidated=absent, sent_id=absent, ordinal=absent, video_bytes=absent;
    FrameTimes times;
    // AC-082. retry_mode is 0 off, 1 immediate, 2 delayed 1 ms, 3 delayed 4 ms,
    // 4 delayed 4 ms with a second look. delay_state follows readback::DelayState. retry_slack is signed and never "unavailable".
    Cell retry_mode=absent, eligible=absent, delay_state=absent, retry_due=absent;
    Cell since_miss=absent, retry_slack=absent;
    Cell wait_requested=absent, wait=absent, oversleep=absent;
    // Build 33. Written only in retry mode 4. retry_result and retry_maps stay
    // those of the first retry. second_skip follows readback::SecondSkip and is
    // blank after an attempt or without older work. second_slack is signed.
    Cell second_skip=absent, second_start=absent, second_end=absent;
    Cell second_slack=absent, second_result=absent;
    // Build 35. Written in retry mode 4 with and without early submission, so
    // both arms compare. All other cells keep describing the regular tick only,
    // except that the *_ns stages add up everything since the previous row.
    // pre_skip follows early::Skip and is blank after a submission. pre_origin is
    // the tick that decided the opportunity. Both slacks are signed and blank
    // without their check. pre_age is signed too.
    Cell pre_enabled=absent, pre_eligible=absent, pre_origin=absent, pre_skip=absent;
    Cell pre_drain_slack=absent, pre_copy_slack=absent, pre_begin=absent, pre_end=absent;
    Cell pre_generation=absent, pre_source=absent, pre_age=absent;
    Cell pre_submitted=absent, pre_slot=absent, pre_job=absent;
    // Whether image_id and sent_id came from an early submission, and the early
    // submission among discarded_id1..3.
    Cell image_pre=absent, sent_pre=absent, pre_discarded=absent;
    // Build 39. Written only with the follow-up option. The pre_* cells describe
    // the one attempt of the wait at either depth. follow_eligible tells whether
    // it was a follow-up and follow_first the tick of the first submission it
    // follows. follow_skip is why no follow-up was submitted, as early::Skip. It
    // is blank after one and if the previous tick had no early submission.
    // pre_depth is the depth of the job that reached the GPU queue, 0 for none.
    Cell follow_eligible=absent, follow_first=absent, follow_skip=absent, pre_depth=absent;

    // Before the wait. Stays as it is if the wait never drains the pool.
    void offered(const fr::early::Opportunity& chance,bool enabled) noexcept {
        pre_enabled=enabled;
        pre_eligible=chance.eligible();
        if (chance.known()) pre_origin=cell(chance.tick);
        pre_skip=cell(chance.eligible() ? fr::early::Skip::no_drain : chance.skip);
        pre_submitted=0;
        const bool follows=chance.eligible() && chance.depth==2;
        follow_eligible=follows;
        pre_depth=0;
        if (follows) {
            follow_first=cell(chance.tick);
            follow_skip=pre_skip;
        } else if (!chance.known() || chance.follow!=fr::early::Skip::no_send) {
            follow_skip=cell(chance.known() ? chance.follow : chance.skip);
        }
    }
    void decided(const fr::early::Attempt& a,uint64_t due_ns) noexcept {
        pre_skip=a.submitted() ? absent : cell(a.skip);
        if (follow_eligible==1) follow_skip=pre_skip;
        pre_depth=cell(uint64_t{a.depth});
        pre_drain_slack=cell(due_ns)-cell(a.drained);
        if (a.checked) pre_copy_slack=cell(due_ns)-cell(a.checked);
        if (!a.begin) return;
        pre_begin=cell(a.begin);
        pre_end=cell(a.end);
    }
    void looked_again(const readback::Second& s,uint64_t due_ns) noexcept {
        if (s.skip!=readback::SecondSkip::none) second_skip=cell(s.skip);
        if (s.checked) second_slack=cell(due_ns)-cell(s.checked);
        if (!s.attempted()) return;
        second_start=cell(s.begin);
        second_end=cell(s.end);
        second_result=retry_cell(s.outcome);
    }
    // at is the time of the retry decision, or zero if there was none.
    void retried(const readback::Pass& pass,const readback::Delay& d,uint64_t due_ns,uint64_t at) noexcept {
        eligible=pass.eligible();
        if (pass.prior()) retry_due=cell(due_ns);
        if (d.state!=readback::DelayState::none) delay_state=cell(d.state);
        if (d.waited()) {
            wait_requested=cell(d.requested);
            wait=cell(d.duration());
            oversleep=cell(d.oversleep());
        }
        if (!at) return;
        since_miss=at>pass.missed_at() ? cell(at-pass.missed_at()) : 0;
        retry_slack=cell(due_ns)-cell(at);
    }
    void start(uint64_t stream_id,uint32_t rate,uint64_t expected_tick,uint64_t due_ns) noexcept {
        stream=cell(stream_id); fps=cell(uint64_t{rate});
        expected=cell(expected_tick); due=cell(due_ns);
    }
    void begin(uint64_t id,uint64_t slot_ns,uint64_t at) noexcept {
        tick=cell(id); slot=cell(slot_ns); actual=cell(at);
        skipped=tick-expected;
        stage=cell(FrameStage::checks);
    }
    void enter(FrameStage next) noexcept { stage=cell(next); }
    void end(FrameOutcome result) noexcept { outcome=cell(result); }
    // Only after the whole packet was accepted by the local socket.
    void sent(FrameOutcome result,Cell packet) noexcept {
        end(result);
        sent_id=image; // Stays blank without a WGC generation.
        sent_pre=image_pre;
        ordinal=packet;
        invalidated=0;
    }
    // Classifies an exit that no regular path has explained.
    void close() noexcept {
        if (outcome!=absent) return;
        if (stage==cell(FrameStage::capture)) end(FrameOutcome::capture_failed);
        else if (stage==cell(FrameStage::video_write))
            end(video_bytes>0 ? FrameOutcome::partial_write : FrameOutcome::write_failed);
        else end(FrameOutcome::aborted);
    }

    template<class Emit> void fields(Emit put) const {
        auto minus=[](Cell a,Cell b) {
            return a<=unavailable || b<=unavailable ? absent : a-b;
        };
        put("","row",cell(row)); put("","lost_before",cell(lost_before));
        put("","stream",stream); put("","fps",fps);
        put("","expected_tick",expected); put("","tick",tick);
        put("","due_ns",due); put("","slot_ns",slot); put("","actual_ns",actual);
        put("","late_ns",minus(actual,due));
        put("","skipped_first",skipped>0 ? expected : absent); put("","skipped",skipped);
        put("","mode",mode); put("","outcome",outcome); put("","stage",stage);
        early.fields("early_",put);
        regular.fields("tick_",put);
        put("","generation",generation); put("","selected_state",selected_state);
        put("","selected_schedule_ns",minus(selected_stamp,slot));
        put("","selected_age_ns",selected_age);
        put("","pending_before",pending_before); put("","dirty_before_id",dirty_before);
        put("","copied",copied); put("","overwritten_id",overwritten);
        put("","submitted_id",submitted);
        put("","first_result",first_result); put("","first_maps",first_maps);
        put("","pending_normal",pending_normal); put("","dirty_after_id",dirty_after);
        put("","retry_active",retry_active); put("","retry_result",retry_result);
        put("","retry_maps",retry_maps); put("","pending_end",pending_end);
        put("","collected_id",collected); put("","discarded",discarded);
        put("","discarded_id1",discards[0]); put("","discarded_id2",discards[1]);
        put("","discarded_id3",discards[2]);
        put("","image_id",image); put("","invalidated",invalidated);
        put("","sent_id",sent_id); put("","sent_ordinal",ordinal);
        put("","video_bytes_accepted",video_bytes);
        std::size_t i=0;
        FrameTimes::stages(Bucket{},[&](const char* name,const Duration&) {
            const auto& part=times.parts[i++];
            put("",name,part.count ? cell(part.total) : absent);
        });
        // Appended in build 27. retry_ns above excludes retry_wait_ns.
        put("","retry_mode",retry_mode); put("","retry_eligible",eligible);
        put("","retry_delay_state",delay_state); put("","retry_due_ns",retry_due);
        put("","miss_to_retry_ns",since_miss); put("","retry_slack_ns",retry_slack);
        put("","retry_wait_requested_ns",wait_requested); put("","retry_wait_ns",wait);
        put("","retry_wait_oversleep_ns",oversleep);
        // Fixed for the whole process, so the header and every row agree. All
        // other modes keep the previous format.
        if (!readback::paired) return;
        put("","second_skip",second_skip);
        put("","second_start_qpc_ns",second_start); put("","second_end_qpc_ns",second_end);
        put("","second_slack_ns",second_slack); put("","second_result",second_result);
        // Appended in build 35.
        put("","pre_enabled",pre_enabled); put("","pre_eligible",pre_eligible);
        put("","pre_origin_tick",pre_origin); put("","pre_skip",pre_skip);
        put("","pre_drain_slack_ns",pre_drain_slack); put("","pre_copy_slack_ns",pre_copy_slack);
        put("","pre_begin_qpc_ns",pre_begin); put("","pre_end_qpc_ns",pre_end);
        put("","pre_generation",pre_generation); put("","pre_source_id",pre_source);
        put("","pre_source_age_ns",pre_age); put("","pre_submitted_id",pre_submitted);
        put("","pre_slot",pre_slot); put("","pre_job",pre_job);
        put("","image_pre",image_pre); put("","sent_pre",sent_pre);
        put("","pre_discarded_id",pre_discarded);
        // Appended in build 39. Also fixed for the whole process.
        if (!fr::early::followup) return;
        put("","follow_eligible",follow_eligible); put("","follow_first_tick",follow_first);
        put("","follow_skip",follow_skip); put("","pre_depth",pre_depth);
    }
};
static_assert(std::is_trivially_copyable_v<FrameTick>);

inline std::string frame_header() {
    std::string s;
    FrameTick{}.fields([&](const char* prefix,const char* name,Cell) {
        if (!s.empty()) s+='\t';
        s+=prefix; s+=name;
    });
    return s+'\n';
}
inline std::string frame_line(const FrameTick& t) {
    std::string s;
    bool first=true;
    t.fields([&](const char*,const char*,Cell value) {
        if (!first) s+='\t';
        first=false;
        if (value==unavailable) s+="-1";
        else if (value!=absent) s+=std::to_string(value);
    });
    return s+'\n';
}

// Bound only inside the active sender thread, like the profile bucket.
inline thread_local FrameTick* frame_active=nullptr;
using FrameSink=void (*)(const FrameTick&) noexcept;

// Publishes exactly one row on every way out of a tick, including exceptions.
template<class Finish>
class FrameScope {
    FrameSink sink;
    Finish finish;
public:
    FrameTick row{};
    FrameScope(FrameSink output,Finish last) noexcept : sink(output),finish(last) { frame_active=&row; }
    FrameScope(const FrameScope&)=delete;
    FrameScope& operator=(const FrameScope&)=delete;
    ~FrameScope() {
        frame_active=nullptr;
        finish(row);
        row.close();
        sink(row);
    }
};

// Follows candidate ids through one WGC capture. The state mirrors the pool,
// source texture and staging ring, so ids survive ticks but never leave their
// generation. Without begin() every call does nothing.
class FrameSource {
public:
    static constexpr std::size_t ring=4;
private:
    static inline std::atomic<uint64_t> generations{0};
    uint64_t generation=0, last=0, held=0, selected=0, dirty=0, image=0;
    std::array<uint64_t,ring> slots{};
    std::array<bool,ring> slot_pre{}; // Build 35. Submitted before a tick.
    bool image_pre=false, pre=false;
    enum class Look { normal, retry, second };
    bool early=false;
    Look look=Look::normal;

    FrameTick* row() const noexcept { return generation ? frame_active : nullptr; }
    FrameDrain* drain() const noexcept {
        auto* r=row();
        return r ? (early ? &r->early : &r->regular) : nullptr;
    }
public:
    void begin() noexcept {
        generation=generations.fetch_add(1,std::memory_order_relaxed)+1;
        enter();
    }
    void enter() noexcept {
        if (auto* r=row()) {
            r->generation=cell(generation);
            r->image=cell(image);
            r->image_pre=image_pre;
        }
    }
    // Build 35. Between these calls take(), stamp(), copied() and submitted()
    // fill the pre_* cells and leave those of the regular tick alone.
    void begin_pre() noexcept {
        pre=true;
        if (auto* r=row()) r->pre_generation=cell(generation);
    }
    void job(uint64_t id) noexcept { if (auto* r=row(); r && pre) r->pre_job=cell(id); }
    void end_pre() noexcept { pre=false; }
    // For the GPU trace. The candidate last submitted to a slot, 0 for none.
    uint64_t current() const noexcept { return generation; }
    uint64_t submitted_id(std::size_t slot) const noexcept { return slots[slot]; }
    // For the early window trace. The candidate held for the next tick and the
    // one taken last, 0 for none.
    uint64_t held_id() const noexcept { return held; }
    uint64_t selected_id() const noexcept { return selected; }

    // A drain counts as failed until it ends.
    void begin_drain(bool before_tick) noexcept {
        early=before_tick;
        if (auto* d=drain()) {
            *d={};
            d->state=cell(DrainState::failed);
            d->generation=cell(generation);
            d->held_before=cell(held);
            d->count=d->replaced=0;
        }
    }
    void notifications(Cell n) noexcept { if (auto* d=drain()) d->notifications=n; }
    void dequeued() noexcept {
        if (!generation) return;
        ++last;
        if (auto* d=drain()) {
            if (!d->count++) d->first=cell(last);
            d->last=cell(last);
            if (held) ++d->replaced;
        }
        held=last;
    }
    void end_drain(bool limit) noexcept {
        if (auto* d=drain()) {
            d->state=cell(DrainState::completed);
            d->limit=limit;
            d->choice=cell(held);
        }
    }
    void clear_held() noexcept { held=0; }

    void before(std::size_t pending) noexcept {
        if (auto* r=row()) {
            r->pending_before=cell(uint64_t{pending});
            r->dirty_before=cell(dirty);
            r->copied=r->submitted=r->collected=r->discarded=0;
        }
    }
    void take() noexcept {
        selected=held;
        held=0;
        if (auto* r=row(); r && selected) {
            if (pre) r->pre_source=cell(selected);
            else r->selected_state=cell(StampState::unknown);
        }
    }
    // raw is SystemRelativeTime in 100 ns units, clock the QPC time in ns.
    void stamp(int64_t raw,uint64_t clock) noexcept {
        auto* r=row();
        if (!r || !selected) return;
        if (pre) {
            if (raw>0 && raw<=INT64_MAX/100 && clock<=uint64_t{INT64_MAX}) r->pre_age=cell(clock)-raw*100;
            return;
        }
        if (!raw) { r->selected_state=cell(StampState::zero); return; }
        if (raw<0 || raw>INT64_MAX/100 || clock>uint64_t{INT64_MAX}) return; // Unknown.
        r->selected_state=cell(static_cast<uint64_t>(raw)<=clock/100 ? StampState::valid
                                                                  : StampState::future);
        r->selected_stamp=raw*100;
        r->selected_age=cell(clock)-r->selected_stamp;
    }
    // The selected frame now occupies the source texture.
    void copied() noexcept {
        if (auto* r=row(); r && !pre) { r->copied=1; r->overwritten=cell(dirty); }
        dirty=selected;
    }
    void submitted(std::size_t slot) noexcept {
        if (!generation) return;
        slots[slot]=dirty;
        slot_pre[slot]=pre;
        if (auto* r=row()) {
            (pre ? r->pre_submitted : r->submitted)=cell(dirty);
            if (pre) r->pre_slot=cell(uint64_t{slot});
        }
        dirty=0;
    }

    void begin_pass(bool retry) noexcept {
        look=retry ? Look::retry : Look::normal;
        if (auto* r=row()) {
            result(*r)=cell(MapResult::no_eligible);
            maps(*r)=0;
            if (retry) r->pending_end=absent;
        }
    }
    // Build 33. Leaves the result and count of the first retry alone.
    void begin_second() noexcept {
        look=Look::second;
        if (auto* r=row()) r->pending_end=absent;
    }
    // An attempt counts as failed until busy() or collected() follows.
    void attempt() noexcept {
        if (auto* r=row()) {
            result(*r)=cell(MapResult::error);
            if (look!=Look::second) ++maps(*r);
        }
    }
    void busy() noexcept { if (auto* r=row()) result(*r)=cell(MapResult::busy); }
    // Call before the ring advances. The older slots are dropped.
    void collected(std::size_t oldest,std::size_t older) noexcept {
        if (!generation) return;
        image=slots[(oldest+older)%ring];
        image_pre=slot_pre[(oldest+older)%ring];
        if (auto* r=row()) {
            r->image_pre=image_pre;
            for (std::size_t i=0;i<older;++i)
                if (slot_pre[(oldest+i)%ring]) r->pre_discarded=cell(slots[(oldest+i)%ring]);
            result(*r)=cell(MapResult::success);
            r->collected=r->image=cell(image);
            r->discarded=cell(uint64_t{older});
            for (std::size_t i=0;i<older && i<r->discards.size();++i)
                r->discards[i]=cell(slots[(oldest+i)%ring]);
        }
    }
    void end_normal(std::size_t pending) noexcept {
        if (auto* r=row()) {
            r->pending_normal=r->pending_end=cell(uint64_t{pending});
            r->dirty_after=cell(dirty);
        }
    }
    void end_retry(std::size_t pending) noexcept {
        if (auto* r=row()) r->pending_end=cell(uint64_t{pending});
    }
private:
    Cell& result(FrameTick& r) const noexcept {
        return look==Look::second ? r.second_result : look==Look::retry ? r.retry_result : r.first_result;
    }
    // Only for the normal pass and the first retry.
    Cell& maps(FrameTick& r) const noexcept { return look==Look::normal ? r.first_maps : r.retry_maps; }
};

enum class FrameEnd { stop, cap, failure };
inline constexpr uint64_t frame_file_limit=64ull*1024*1024;
inline constexpr uint64_t frame_footer_reserve=96;

struct NeverCapped { bool operator()() const noexcept { return false; } };

// Shared worker only. available(i) waits for a contiguous batch, returning
// i on shutdown. release(i) gives every slot before i back to its producers.
// capped() tells after shutdown whether the producer stopped at its own limit.
template<class Output,class Available,class Format,class Release,class Lost,class Capped=NeverCapped>
bool drain_trace(Output& write,uint64_t used,uint64_t limit,
                 Available available,Format format,Release release,Lost lost,Capped capped={}) {
    auto store=[&](const std::string& text) noexcept {
        try { return bool(write(text)); } catch (...) { return false; }
    };
    uint64_t i=0, written=0, discarded=0;
    auto state=FrameEnd::stop;
    for (;;) {
        const auto last=available(i);
        if (last==i) break;
        std::string lines;
        uint64_t batch=0;
        try {
            while (state==FrameEnd::stop && i<last && lines.size()<65536) {
                const auto line=format(i);
                if (used+lines.size()+line.size()+frame_footer_reserve>limit) {
                    state=FrameEnd::cap;
                    break;
                }
                lines+=line;
                ++batch;
                ++i;
            }
        } catch (...) { state=FrameEnd::failure; }
        if (state!=FrameEnd::stop) {
            discarded+=last-i;
            i=last;
        }
        release(i);
        if (!batch) continue;
        if (store(lines)) {
            used+=lines.size();
            written+=batch;
        } else {
            state=FrameEnd::failure;
            discarded+=batch;
        }
    }
    if (state==FrameEnd::stop && capped()) state=FrameEnd::cap;
    // A failed write can leave a partial line. Keep the footer separate.
    const auto footer=std::string(state==FrameEnd::failure ? "\n" : "")+"#end\t"+
        std::to_string(static_cast<int>(state))+'\t'+std::to_string(written)+'\t'+
        std::to_string(lost()+discarded)+'\n';
    return store(footer) && state!=FrameEnd::failure;
}

// One producer for the process, one file worker. push() never waits. After the
// size limit or a write failure the worker keeps discarding, so that the
// footer has the exact loss. A missing footer means incomplete output.
// Row needs row and lost_before. Line formats it on the worker.
template<class Row,std::size_t Capacity,std::string (*Line)(const Row&)>
class TraceQueue {
    static_assert(Capacity>0);
    static constexpr uint64_t closed=uint64_t{1}<<63;
    std::array<Row,Capacity> slots{};
    std::atomic<uint64_t> published{0}, consumed{0};
    uint64_t attempts=0, dropped=0, pending_loss=0; // Producer only until finish().
public:
    bool push(const Row& tick) noexcept {
        ++attempts;
        const auto i=published.load();
        if (i-consumed.load()>=Capacity) {
            ++dropped;
            ++pending_loss;
            return false;
        }
        auto& slot=slots[static_cast<std::size_t>(i%Capacity)];
        slot=tick;
        slot.row=attempts;
        slot.lost_before=pending_loss;
        pending_loss=0;
        published.store(i+1);
        published.notify_one();
        return true;
    }
    void finish() noexcept {
        published.fetch_or(closed);
        published.notify_one();
    }
    // used is what the file already holds. limit includes the footer.
    template<class Output>
    bool drain(Output write,uint64_t used=0,uint64_t limit=frame_file_limit) {
        auto available=[&](uint64_t i) {
            auto end=published.load();
            while (end==i) {
                published.wait(i);
                end=published.load();
            }
            return end & ~closed;
        };
        auto format=[&](uint64_t i) { return Line(slots[static_cast<std::size_t>(i%Capacity)]); };
        return drain_trace(write,used,limit,available,format,
                           [&](uint64_t i){ consumed.store(i); },[&]{ return dropped; });
    }
};
template<std::size_t Capacity> using FrameQueue=TraceQueue<FrameTick,Capacity,frame_line>;
} // namespace fr::perf
