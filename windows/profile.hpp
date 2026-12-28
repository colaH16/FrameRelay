#pragma once
// AC-030. Numeric diagnostics only. The video thread never formats text or writes files.
#include "timeline.hpp"
#include "wgc_trial.hpp"
#include "tcp_profile.hpp"
#include "readback_retry.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace fr::perf {
inline uint64_t clock_ns() noexcept {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Duration {
    uint64_t count{}, total{}, peak{};
    void merge(const Duration& other) noexcept {
        count += other.count;
        total += other.total;
        peak = (std::max)(peak, other.peak);
    }
    void add(uint64_t ns) noexcept { merge({1,ns,ns}); }
};

// AC-074. seen means at least one live WGC tick reached the retry decision.
// Without it, or with the option inactive, the counts are unknown, not zero.
struct RetryStats {
    bool seen{}, enabled{};
    uint64_t no_prior{}, prior_busy{}, success{}, busy{}, deadline{}, errors{};
    Duration time; // Excludes the wait of the delayed mode.
    // AC-082. eligible is counted the same way in all retry modes: a missed first
    // pass with older work pending and a submission in the same tick.
    unsigned mode{}; // AC-101. Same code as the per-frame trace.
    uint64_t eligible{}, eligible_success{}, eligible_busy{}, eligible_deadline{};
    uint64_t eligible_errors{}, eligible_sent{};
    Duration since_miss, wait_requested, wait, oversleep;
    uint64_t slack_total{}, slack_min{UINT64_MAX}; // Same count as since_miss.
    std::array<uint64_t,static_cast<std::size_t>(readback::DelayState::stopped)+1> delays{};
    uint64_t delay_count(readback::DelayState state) const noexcept {
        return delays[static_cast<std::size_t>(state)];
    }
    void observe(bool on,bool late=false,bool longer=false,bool pair=false) noexcept {
        seen=true; enabled=on; mode=readback::mode_code(on,late,longer,pair);
    }
    // In mode 4, note() and decide() get the final outcome of the tick, once.
    // time then covers both looks, slack and since_miss belong to the first.
    // at is the time of the retry decision, or zero if there was none.
    void decide(const readback::Pass& pass,const readback::Delay& d,readback::Outcome outcome,
                uint64_t due,uint64_t at) noexcept {
        using readback::Outcome;
        if (d.state!=readback::DelayState::none) ++delays[static_cast<std::size_t>(d.state)];
        if (d.waited()) {
            wait_requested.add(d.requested);
            wait.add(d.duration());
            oversleep.add(d.oversleep());
        }
        if (!at) return;
        since_miss.add(at>pass.missed_at() ? at-pass.missed_at() : 0);
        const uint64_t slack=due>at ? due-at : 0;
        slack_total+=slack;
        slack_min=(std::min)(slack_min,slack);
        if (!pass.eligible()) return;
        ++eligible;
        if (outcome==Outcome::success) ++eligible_success;
        else if (outcome==Outcome::busy) ++eligible_busy;
        else if (outcome==Outcome::deadline) ++eligible_deadline;
        else if (outcome==Outcome::error) ++eligible_errors;
    }
    void note(readback::Outcome outcome) noexcept {
        using readback::Outcome;
        switch (outcome) {
        case Outcome::no_prior: ++no_prior; return;
        case Outcome::deadline: ++deadline; break;
        case Outcome::success: ++success; break;
        case Outcome::busy: ++busy; break;
        case Outcome::error: ++errors; break;
        default: return;
        }
        ++prior_busy;
    }
    void merge(const RetryStats& o) noexcept {
        if (!o.seen) return;
        seen=true; enabled=enabled || o.enabled;
        no_prior+=o.no_prior; prior_busy+=o.prior_busy; success+=o.success;
        busy+=o.busy; deadline+=o.deadline; errors+=o.errors;
        time.merge(o.time);
        mode=(std::max)(mode,o.mode);
        eligible+=o.eligible; eligible_success+=o.eligible_success;
        eligible_busy+=o.eligible_busy; eligible_deadline+=o.eligible_deadline;
        eligible_errors+=o.eligible_errors; eligible_sent+=o.eligible_sent;
        since_miss.merge(o.since_miss); wait_requested.merge(o.wait_requested);
        wait.merge(o.wait); oversleep.merge(o.oversleep);
        slack_total+=o.slack_total; slack_min=(std::min)(slack_min,o.slack_min);
        for (std::size_t i=0;i<delays.size();++i) delays[i]+=o.delays[i];
    }
};

// AC-074. Tick ids of retried frames that were sent, oldest first. An id equals
// the video packet sequence within the stream. Later ones are only counted.
struct RetrySent {
    std::array<uint64_t,8> ticks{};
    uint64_t count{};
    void add(uint64_t tick) noexcept {
        if (count<ticks.size()) ticks[static_cast<std::size_t>(count)]=tick;
        ++count;
    }
    std::size_t used() const noexcept {
        return static_cast<std::size_t>((std::min)(count,uint64_t{ticks.size()}));
    }
    uint64_t omitted() const noexcept { return count-used(); }
};

struct Bucket {
    RetryStats retry;
    MediaWrites audio_tcp,video_tcp;
    trial::Config config{};
    trial::Counts callback_intervals{};
    Duration held, future;
    uint64_t zero_stamp{}, clock_error{}, stamp_error{};
    Duration sleep, late, video_poll, acquire, submit, map, memcpy_time, audio, send;
    Duration gpu_copy, gpu_pack, gpu_readback;
    uint64_t acquired{}, submitted{}, collected{}, ring_full{}, map_busy{}, discarded{};
    uint64_t gpu_invalid{}, gpu_skipped{};
    // AC-032/033. Append to the v13 schema, preserving all old column offsets.
    Duration prepare, frame_age, frame_interval, audio_read, audio_send, wake_late, control;
    uint64_t arrivals{}, notification_polls{}, dequeued{}, superseded{}, empty_polls{};
    uint64_t early_polls{}, early_hits{}, drain_limit{}, empty_ticks{}, empty_run_max{};
    uint64_t gpu_wait_ticks{}, submit_wait_ticks{}, nonadvancing{}, timestamp_missing{};
    uint64_t collected_id{}, sent_id{};
    // AC-038. Preserve the old age/interval population. A future timestamp
    // contributes its magnitude to a separate series, never an unsigned age.
    void observe_stamp(int64_t raw, uint64_t ns, uint64_t& previous) noexcept {
        if (raw<=0) ++zero_stamp;
        else if (static_cast<uint64_t>(raw)<=ns/100) {
            const auto stamp=static_cast<uint64_t>(raw)*100;
            frame_age.add(ns-stamp);
            if (previous && stamp>previous) frame_interval.add(stamp-previous);
            else if (previous) ++nonadvancing;
            previous=stamp;
            return;
        } else {
            const auto delta=static_cast<uint64_t>(raw)-ns/100;
            if (delta<=UINT64_MAX/100) future.add(delta*100-ns%100);
            else ++stamp_error;
        }
        previous=0;
        ++timestamp_missing;
    }
    template<class F> static void stages(F emit) {
        emit("wgc_prepare",&Bucket::prepare);
        emit("wgc_age",&Bucket::frame_age);
        emit("wgc_interval",&Bucket::frame_interval);
        emit("audio_read",&Bucket::audio_read);
        emit("audio_send",&Bucket::audio_send);
        emit("wake_late",&Bucket::wake_late);
        emit("control",&Bucket::control);
    }
    template<class F> static void counters(F emit) {
        emit("wgc_notifications",&Bucket::arrivals);
        emit("wgc_notification_polls",&Bucket::notification_polls);
        emit("wgc_dequeued",&Bucket::dequeued);
        emit("wgc_superseded",&Bucket::superseded);
        emit("wgc_empty_polls",&Bucket::empty_polls);
        emit("wgc_early_polls",&Bucket::early_polls);
        emit("wgc_early_hits",&Bucket::early_hits);
        emit("wgc_drain_limit",&Bucket::drain_limit);
        emit("wgc_empty_ticks",&Bucket::empty_ticks);
        emit("gpu_wait_ticks",&Bucket::gpu_wait_ticks);
        emit("submit_wait_ticks",&Bucket::submit_wait_ticks);
        emit("wgc_nonadvancing",&Bucket::nonadvancing);
        emit("wgc_timestamp_missing",&Bucket::timestamp_missing);
    }
    // The same list drives aggregation and serialization.
    template<class F> static void durations(F emit) {
        emit("timer_wait",&Bucket::sleep);
        emit("late",&Bucket::late);
        emit("video_poll",&Bucket::video_poll);
        emit("acquire",&Bucket::acquire);
        emit("submit",&Bucket::submit);
        emit("map",&Bucket::map);
        emit("memcpy",&Bucket::memcpy_time);
        emit("audio",&Bucket::audio);
        emit("video_send",&Bucket::send);
        emit("gpu_copy",&Bucket::gpu_copy);
        emit("gpu_pack",&Bucket::gpu_pack);
        emit("gpu_readback",&Bucket::gpu_readback);
    }
    void merge(const Bucket& b) noexcept {
        retry.merge(b.retry);
        audio_tcp.merge(b.audio_tcp);
        video_tcp.merge(b.video_tcp);
        if (b.config.status!=trial::Status::absent) config=b.config;
        for (size_t i=0;i<trial::bins;++i) callback_intervals[i]+=b.callback_intervals[i];
        held.merge(b.held); future.merge(b.future);
        zero_stamp+=b.zero_stamp; clock_error+=b.clock_error; stamp_error+=b.stamp_error;
        durations([&](const char*,auto field) { (this->*field).merge(b.*field); });
        stages([&](const char*,auto field) { (this->*field).merge(b.*field); });
        counters([&](const char*,auto field) { this->*field+=b.*field; });
        empty_run_max=(std::max)(empty_run_max,b.empty_run_max);
        if (b.collected_id) collected_id=b.collected_id;
        if (b.sent_id) sent_id=b.sent_id;
        acquired+=b.acquired; submitted+=b.submitted; collected+=b.collected;
        ring_full+=b.ring_full; map_busy+=b.map_busy; discarded+=b.discarded;
        gpu_invalid+=b.gpu_invalid; gpu_skipped+=b.gpu_skipped;
    }
};

// Bound only inside the active sender thread. No pointer crosses the writer boundary.
inline thread_local Bucket* active=nullptr;
struct Bind {
    explicit Bind(Bucket* b) noexcept { active=b; }
    ~Bind() { active=nullptr; }
    Bind(const Bind&)=delete;
    Bind& operator=(const Bind&)=delete;
};

enum class Mode { Waiting, Blocked, DXGI, WGC, ProbeNone, ProbeWgc };
struct Stream {
    uint64_t id;
    uint32_t width, height, fps;
    bool hdr, packed;
};
struct Row {
    Stream stream{};
    Mode mode{};
    uint64_t index{}, start_ns{}, end_ns{}, ticks{}, missed{}, fresh{}, repeats{}, video_bytes{};
    Bucket data{};
    Gap gap{};
    uint64_t dropped_rows{}, repeat_pending{}, repeat_idle{}, synthetic{};
    RetrySent retry_sent{};
};
static_assert(std::is_trivially_copyable_v<Row>);

using Sink=void (*)(const Row&) noexcept;
class Recorder {
    Sink sink;
    Stream stream;
    Row row{};
    uint64_t origin, next=0, index=0;
    void flush(uint64_t time) noexcept {
        if (!row.ticks) return;
        row.end_ns=time-origin;
        sink(row);
        row={};
    }
public:
    Recorder(Stream s,uint64_t start,Sink output) noexcept : sink(output),stream(s),origin(start) {}
    Recorder(const Recorder&)=delete;
    Recorder& operator=(const Recorder&)=delete;
    ~Recorder() { flush(clock_ns()); }

    // Bucket boundaries follow tick starts. Never mix different sources or connections.
    void record(uint64_t at,uint64_t tick,Mode mode,const Bucket& b,uint64_t bytes,Gap gap={}) noexcept {
        // One contiguous missing range per row, including across timer buckets.
        if (row.ticks && ((row.missed && tick>next) || mode!=row.mode ||
            ((mode==Mode::WGC || mode==Mode::ProbeWgc) && row.data.config!=b.config) ||
            at-origin-row.start_ns>=1'000'000'000))
            flush(at);
        if (!row.ticks) {
            row.stream=stream;
            row.mode=mode;
            row.index=++index;
            row.start_ns=at-origin;
        }
        ++row.ticks;
        if (tick>next) {
            row.missed=tick-next;
            uint64_t total=0;
            for (auto n:gap.counts) total+=n;
            if (total!=row.missed || gap.first!=next || gap.last!=tick-1) {
                gap={};
                gap.first=next; gap.last=tick-1; gap.omitted=row.missed;
                gap.counts[static_cast<size_t>(Phase::unknown)]=row.missed;
            }
            row.gap=gap;
        }
        next=tick+1;
        if (bytes) {
            if (mode==Mode::ProbeNone || mode==Mode::ProbeWgc) ++row.synthetic;
            else if (b.collected) ++row.fresh;
            else {
                ++row.repeats;
                if (b.gpu_wait_ticks || b.submit_wait_ticks) ++row.repeat_pending;
                else ++row.repeat_idle;
            }
            row.video_bytes+=bytes;
            // AC-074. bytes is set only after the source check and full send.
            if (mode==Mode::WGC && b.retry.success) {
                row.retry_sent.add(tick);
                if (b.retry.eligible) ++row.data.retry.eligible_sent;
            }
        }
        row.data.merge(b);
    }
};

inline std::string csv_header() {
    std::string s="stream,row,start_ns,end_ns,mode,width,height,target_fps,color,format,ticks,missed_ticks,"
                  "fresh_sent,repeat_sent,video_bytes,acquired,submitted,collected,ring_full,map_busy,"
                  "discarded,gpu_invalid,gpu_skipped";
    auto header=[&](const char* name,auto) {
        for (const char* suffix:{"_n","_mean_ns","_max_ns"}) { s+=','; s+=name; s+=suffix; }
    };
    Bucket::durations(header);
    Bucket::stages(header);
    Bucket::counters([&](const char* name,auto) { s+=','; s+=name; });
    s+=",wgc_empty_run_max,last_collected_id,last_sent_id,dropped_rows,miss_first,miss_last,miss_late_ns"
       ",repeat_pending,repeat_idle,miss_trace,miss_trace_omitted"
       ",miss_control,miss_video,miss_audio_read,miss_audio_send,miss_video_send,miss_wake,miss_mixed,miss_unknown";
    s+=",wgc_trial,wgc_status,wgc_pool,wgc_min_100ns"
       ",wgc_cb_lt5,wgc_cb_5_10,wgc_cb_10_15,wgc_cb_15_17,wgc_cb_17_20,wgc_cb_ge20"
       ",wgc_held_n,wgc_held_mean_ns,wgc_held_max_ns,wgc_future_n,wgc_future_mean_ns,wgc_future_max_ns"
       ",wgc_stamp_nonpositive,wgc_clock_error,wgc_stamp_error";
    s+=",synthetic_sent";
    for (const auto prefix: {",tcp_audio_",",tcp_video_"})
        MediaWrites{}.fields([&](const char* name,auto,bool) { s+=prefix; s+=name; });
    s+=",readback_retry_enabled,readback_no_prior,readback_prior_busy,readback_retry_success"
       ",readback_retry_busy,readback_retry_deadline,readback_retry_error"
       ",readback_retry_n,readback_retry_mean_ns,readback_retry_max_ns"
       ",readback_retry_sent_ticks,readback_retry_sent_omitted";
    // AC-082. Appended in build 27.
    s+=",readback_retry_mode,readback_eligible,readback_eligible_success,readback_eligible_busy"
       ",readback_eligible_deadline,readback_eligible_error,readback_eligible_sent"
       ",readback_miss_to_retry_n,readback_miss_to_retry_mean_ns,readback_miss_to_retry_max_ns"
       ",readback_retry_slack_mean_ns,readback_retry_slack_min_ns"
       ",readback_delay_no_submission,readback_delay_elapsed,readback_delay_no_slack"
       ",readback_delay_waited,readback_delay_timeout,readback_delay_failed";
    header("readback_wait_requested",0);
    header("readback_wait",0);
    header("readback_wait_oversleep",0);
    s+=",miss_retry_wait";
    return s+'\n';
}
inline std::string csv_row(const Row& r) {
    const auto& b=r.data;
    std::string s=std::to_string(r.stream.id);
    auto value=[&](uint64_t n) { s+=','; s+=std::to_string(n); };
    value(r.index); value(r.start_ns); value(r.end_ns);
    switch (r.mode) {
    case Mode::DXGI: s+=",DXGI"; break;
    case Mode::ProbeNone: s+=",probe_none"; break;
    case Mode::ProbeWgc: s+=",probe_wgc"; break;
    case Mode::WGC: s+=",WGC"; break;
    case Mode::Blocked: s+=",blocked"; break;
    default: s+=",waiting"; break;
    }
    value(r.stream.width); value(r.stream.height); value(r.stream.fps);
    s+=r.stream.hdr?",HDR_PQ":",SDR";
    s+=r.stream.packed?",packed420":",v210";
    value(r.ticks); value(r.missed); value(r.fresh); value(r.repeats); value(r.video_bytes);
    value(b.acquired); value(b.submitted); value(b.collected); value(b.ring_full);
    value(b.map_busy); value(b.discarded); value(b.gpu_invalid); value(b.gpu_skipped);
    auto span=[&](const Duration& duration) {
        value(duration.count);
        if (duration.count) {
            value(duration.total/duration.count);
            value(duration.peak);
        } else s+=",,";
    };
    auto timing=[&](const char*,auto field) { span(b.*field); };
    Bucket::durations(timing);
    Bucket::stages(timing);
    Bucket::counters([&](const char*,auto field) { value(b.*field); });
    value(b.empty_run_max);
    if (b.collected_id) value(b.collected_id); else s+=',';
    if (b.sent_id) value(b.sent_id); else s+=',';
    value(r.dropped_rows);
    if (r.missed) {
        value(r.gap.first); value(r.gap.last); value(r.gap.late_ns);
    } else s+=",,,";
    value(r.repeat_pending);
    value(r.repeat_idle);
    s+=',';
    for (std::size_t i=0;i<r.gap.used;++i) {
        const auto& run=r.gap.trace[i];
        if (i) s+='|';
        s+=std::to_string(static_cast<unsigned>(run.phase)+1);
        s+=':';
        s+=std::to_string(run.slots);
    }
    value(r.gap.omitted);
    for (std::size_t i=0;i<=static_cast<std::size_t>(Phase::unknown);++i) value(r.gap.counts[i]);
    if ((r.mode==Mode::WGC || r.mode==Mode::ProbeWgc) && b.config.status!=trial::Status::absent) {
        value(static_cast<unsigned>(b.config.mode));
        value(static_cast<unsigned>(b.config.status));
        value(b.config.pool);
        if (b.config.interval>=0) value(static_cast<uint64_t>(b.config.interval)); else s+=',';
        for (auto n:b.callback_intervals) value(n);
        timing("wgc_held",&Bucket::held);
        timing("wgc_future",&Bucket::future);
        value(b.zero_stamp); value(b.clock_error); value(b.stamp_error);
    } else s.append(19,',');
    value(r.synthetic);
    auto field=[&](const char*,auto n,bool valid) {
        if (valid) value(static_cast<uint64_t>(n)); else s+=',';
    };
    b.audio_tcp.fields(field);
    b.video_tcp.fields(field);
    const auto& retry=b.retry;
    if (retry.seen) value(retry.enabled); else s+=',';
    if (retry.seen && retry.enabled) {
        value(retry.no_prior); value(retry.prior_busy); value(retry.success);
        value(retry.busy); value(retry.deadline); value(retry.errors);
        value(retry.time.count);
        if (retry.time.count) {
            value(retry.time.total/retry.time.count);
            value(retry.time.peak);
        } else s+=",,";
        s+=',';
        for (std::size_t i=0;i<r.retry_sent.used();++i) {
            if (i) s+='|';
            s+=std::to_string(r.retry_sent.ticks[i]);
        }
        value(r.retry_sent.omitted());
    } else s.append(11,',');
    if (retry.seen) value(retry.mode); else s+=',';
    if (retry.seen && retry.enabled) {
        value(retry.eligible); value(retry.eligible_success); value(retry.eligible_busy);
        value(retry.eligible_deadline); value(retry.eligible_errors); value(retry.eligible_sent);
        span(retry.since_miss);
        if (retry.since_miss.count) {
            value(retry.slack_total/retry.since_miss.count);
            value(retry.slack_min);
        } else s+=",,";
    } else s.append(11,',');
    if (retry.seen && retry.mode>=2) {
        using readback::DelayState;
        for (auto state:{DelayState::no_submission,DelayState::elapsed,DelayState::no_slack,
                         DelayState::waited,DelayState::timed_out,DelayState::failed})
            value(retry.delay_count(state));
        span(retry.wait_requested); span(retry.wait); span(retry.oversleep);
    } else s.append(15,',');
    value(r.gap.counts[static_cast<std::size_t>(Phase::retry_wait)]);
    return s+'\n';
}
} // namespace fr::perf
