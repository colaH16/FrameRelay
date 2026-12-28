#pragma once
// Build 28. Opt-in numeric trace of each WGC submission until its completion.
// Portable. The capture thread fills fixed rows and never formats, allocates
// or writes. No window, process, adapter or endpoint identifiers.
//
// Columns ending in _qpc_ns use the sender's CPU clock. gpu_t0..gpu_t5 are raw
// GPU timestamps in gpu_hz units. The two clocks are never combined here.
#include "frame_trace.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>

namespace fr::perf {
enum class GpuKind { open=1, submit, map, discard, fence, gpu, close };

// The meaning of the result column depends on the kind of the row.
enum class FenceState {     // open, and fence_state of submit
    ready=1, unsupported, setup_failed, overflow, signal_failed, notify_failed, disabled,
    capacity // All observer slots of the process are in use or quarantined.
};
enum class MapOutcome { success=1, busy, error };                 // map
enum class DiscardReason { superseded=1, closed };                // discard
enum class FenceResult { observed=1, removed, unobserved };       // fence
enum class ReadState {                                            // gpu
    valid=1, disjoint, invalid, failed, unavailable, outstanding
};
// gpu_sample of submit. Only sampled is followed by a gpu row.
enum class SampleState { sampled=1, not_due, no_copy, skipped, unavailable };

struct GpuEvent {
    uint64_t row{}, lost_before{}; // Set by the queue. A gap in row is log loss.
    // tick is where the row was recorded, submit_tick where the job was submitted.
    Cell kind=absent, stream=absent, tick=absent, generation=absent;
    Cell job=absent, submit_tick=absent, slot=absent, result=absent;
    Cell begin=absent, end=absent, hresult=absent;
    // submit. begin is the entry of submit(), end the return of Flush.
    Cell candidate=absent, source_tick=absent, previous_job=absent, pending=absent;
    Cell source_copy=absent, readback_copy=absent, signal=absent, flush=absent;
    Cell fence_value=absent, fence_state=absent, gpu_sample=absent;
    // map. pass is 1 for the normal pass, 2 for the retry and 3 for the second
    // look at the same slot in retry mode 4.
    Cell pass=absent, attempt=absent;
    // fence. Number of jobs that one wake of the observer found completed.
    Cell batch=absent;
    // gpu. Earlier polls that found the sample unfinished.
    Cell polls=absent, frequency=absent;
    std::array<Cell,6> ticks{absent,absent,absent,absent,absent,absent};
    // open and close
    Cell arm=absent, jobs=absent, outstanding=absent, overflow=absent;
    Cell failures=absent, abandoned=absent;

    template<class Emit> void fields(Emit put) const {
        put("row",cell(row)); put("lost_before",cell(lost_before));
        put("kind",kind); put("stream",stream); put("tick",tick); put("generation",generation);
        put("job",job); put("submit_tick",submit_tick); put("slot",slot); put("result",result);
        put("begin_qpc_ns",begin); put("end_qpc_ns",end); put("hresult",hresult);
        put("candidate_id",candidate); put("source_tick",source_tick);
        put("previous_job",previous_job); put("pending",pending);
        put("source_copy_qpc_ns",source_copy); put("readback_copy_qpc_ns",readback_copy);
        put("signal_qpc_ns",signal); put("flush_qpc_ns",flush);
        put("fence_value",fence_value); put("fence_state",fence_state); put("gpu_sample",gpu_sample);
        put("pass",pass); put("attempt",attempt); put("fence_batch",batch);
        put("gpu_polls",polls); put("gpu_hz",frequency);
        put("gpu_t0",ticks[0]); put("gpu_t1",ticks[1]); put("gpu_t2",ticks[2]);
        put("gpu_t3",ticks[3]); put("gpu_t4",ticks[4]); put("gpu_t5",ticks[5]);
        put("arm",arm); put("jobs",jobs); put("fence_outstanding",outstanding);
        put("fence_overflow",overflow); put("fence_failures",failures);
        put("fence_events_abandoned",abandoned);
    }
};
static_assert(std::is_trivially_copyable_v<GpuEvent>);

inline std::string gpu_header() {
    std::string s;
    GpuEvent{}.fields([&](const char* name,Cell) {
        if (!s.empty()) s+='\t';
        s+=name;
    });
    return s+'\n';
}
inline std::string gpu_line(const GpuEvent& e) {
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
// Same bounds, footer and loss accounting as the frame trace.
template<std::size_t Capacity> using GpuQueue=TraceQueue<GpuEvent,Capacity,gpu_line>;
using GpuSink=void (*)(const GpuEvent&) noexcept;

// Ids count from 1 for the whole process, so they survive a new generation.
struct JobRef {
    uint64_t id{};
    Cell tick=absent;
};

// One submission while submit() runs.
struct GpuSubmission {
    JobRef job;
    Cell entry=absent, readback_copy=absent, signal=absent, flush=absent, flushed=absent;
    Cell fence_value=absent, fence_state=absent, hresult=absent;
};

// One result of the existing sampled GPU queries.
struct GpuReading {
    JobRef job;
    uint64_t polls{};
    ReadState state=ReadState::outstanding;
    Cell hresult=absent;
    uint64_t frequency{}; // Zero without data.
    std::array<uint64_t,6> ticks{};
};

constexpr Cell error_cell(int32_t hr) noexcept { return cell(uint64_t{static_cast<uint32_t>(hr)}); }

struct FenceNote {
    JobRef job;
    uint64_t value{}, observed{}, batch{};
    FenceResult result{};
};
// abandoned is the number of quarantined slots in the process.
struct FenceTotals { uint64_t outstanding{}, overflow{}, failures{}, abandoned{}; };

// Jobs between the capture thread and the observer thread. Fence values rise
// and one queue completes them in order, so three counters are enough:
// tail <= done <= head. The capture thread owns [done, head) except for the
// observation, and gets an entry back only after done has passed it.
class FenceRing {
public:
    static constexpr std::size_t capacity=64;
    static constexpr uint64_t removed=UINT64_MAX; // Fence value of a lost device.
private:
    struct Entry {
        uint64_t value{};
        JobRef job;
        bool cancelled{};               // Capture thread only.
        uint64_t observed{}, batch{};   // Written by the observer before done.
        bool lost{};
    };
    std::array<Entry,capacity> entries{};
    std::atomic<uint64_t> head{0}, done{0}, armed{0};
    std::atomic<bool> failed{false};
    uint64_t tail=0; // Capture thread only.
    Entry& at(uint64_t i) noexcept { return entries[static_cast<std::size_t>(i%capacity)]; }
    template<class Emit> void take(uint64_t end,Emit& emit) noexcept {
        for (;tail<end;++tail) {
            const auto& e=at(tail);
            if (!e.cancelled)
                emit(FenceNote{e.job,e.value,e.observed,e.batch,
                               e.lost ? FenceResult::removed : FenceResult::observed});
        }
    }
public:
    // Capture thread. Publish before the value can complete. Otherwise the
    // observer could consume the only wake without finding the job.
    bool push(uint64_t value,JobRef job) noexcept {
        const auto i=head.load(std::memory_order_relaxed);
        if (i-tail>=capacity) return false;
        at(i)=Entry{value,job};
        head.store(i+1,std::memory_order_release);
        return true;
    }
    // The newest entry has no usable signal or notification.
    void cancel_last() noexcept { at(head.load(std::memory_order_relaxed)-1).cancelled=true; }
    // Call before asking for the notification of value.
    void arm(uint64_t value) noexcept { armed.store(value,std::memory_order_release); }
    template<class Emit> void harvest(Emit emit) noexcept {
        take(done.load(std::memory_order_acquire),emit);
    }
    // Also gives up everything still open. Never waits.
    template<class Emit> uint64_t leave(Emit emit) noexcept {
        take(done.load(std::memory_order_acquire),emit);
        uint64_t open=0;
        for (const auto end=head.load(std::memory_order_relaxed);tail<end;++tail) {
            const auto& e=at(tail);
            if (e.cancelled) continue;
            ++open;
            // The observer may still write its own fields. Do not read them.
            emit(FenceNote{e.job,e.value,0,0,FenceResult::unobserved});
        }
        return open;
    }
    bool broken() const noexcept { return failed.load(std::memory_order_acquire); }

    // Observer thread. Read the clock after completed, so that the time is
    // never earlier than the completion it stands for.
    uint64_t observe(uint64_t completed,uint64_t now) noexcept {
        const auto end=head.load(std::memory_order_acquire);
        const auto first=done.load(std::memory_order_relaxed);
        auto last=first;
        while (last<end && at(last).value<=completed) ++last;
        for (auto i=first;i<last;++i) {
            auto& e=at(i);
            e.observed=now;
            e.batch=last-first;
            e.lost=completed==removed;
        }
        if (last!=first) done.store(last,std::memory_order_release);
        return last-first;
    }
    void fail() noexcept { failed.store(true,std::memory_order_release); }
    // No requested notification is left that could still use the event.
    bool settled(uint64_t completed) const noexcept {
        return completed>=armed.load(std::memory_order_acquire);
    }
};

// Bounds the observers of the process, including those still retiring. A slot
// that may have a pending notification is quarantined and never leased again.
class FenceBank {
public:
    static constexpr std::size_t capacity=4;
private:
    enum : unsigned { vacant, taken, blocked };
    std::array<std::atomic<unsigned>,capacity> slots{};
    std::size_t count(unsigned state) const noexcept {
        std::size_t n=0;
        for (const auto& slot:slots) n+=slot.load(std::memory_order_acquire)==state;
        return n;
    }
public:
    // Never waits. usable(slot) runs while the slot is held. Returns capacity
    // if there is none.
    template<class Usable> std::size_t acquire(Usable usable) noexcept {
        for (std::size_t i=0;i<capacity;++i) {
            unsigned expected=vacant;
            if (!slots[i].compare_exchange_strong(expected,taken,std::memory_order_acq_rel)) continue;
            if (usable(i)) return i;
            release(i);
        }
        return capacity;
    }
    void release(std::size_t i) noexcept { slots[i].store(vacant,std::memory_order_release); }
    void quarantine(std::size_t i) noexcept { slots[i].store(blocked,std::memory_order_release); }
    std::size_t leased() const noexcept { return count(taken); }
    std::size_t quarantined() const noexcept { return count(blocked); }
};

// Gives the slot back on destruction unless it was quarantined.
class FenceLease {
    FenceBank* bank=nullptr;
    std::size_t index=FenceBank::capacity;
public:
    FenceLease()=default;
    template<class Usable> FenceLease(FenceBank& source,Usable usable) noexcept
        : index(source.acquire(usable)) { if (index<FenceBank::capacity) bank=&source; }
    FenceLease(FenceLease&& other) noexcept
        : bank(std::exchange(other.bank,nullptr)), index(other.index) {}
    FenceLease& operator=(FenceLease&& other) noexcept {
        if (this!=&other) {
            if (bank) bank->release(index);
            bank=std::exchange(other.bank,nullptr);
            index=other.index;
        }
        return *this;
    }
    ~FenceLease() { if (bank) bank->release(index); }
    explicit operator bool() const noexcept { return bank!=nullptr; }
    std::size_t slot() const noexcept { return index; }
    void quarantine() noexcept { if (bank) std::exchange(bank,nullptr)->quarantine(index); }
};

// After the last submission. True once no requested notification is due any
// more, judged only by this fence's value. wait() returns false when the time
// is up or waiting failed. A stale wake just leads to another look.
template<class Completed,class Wait>
bool retire_fence(const FenceRing& ring,Completed completed,Wait wait) noexcept {
    while (!ring.settled(completed()))
        if (!wait()) return ring.settled(completed());
    return true;
}

// Capture-thread policy. Every failure ends only the fence diagnosis. The
// submission itself continues unchanged and its row says what is unknown.
// signal and notify get the fence value and return an HRESULT.
class FenceLane {
    FenceRing& ring;
    uint64_t last=0, overflows=0, failures=0;
    bool disabled=false;
    void fail(GpuSubmission& s,FenceState why,int32_t hr) noexcept {
        ring.cancel_last();
        ++failures;
        disabled=true;
        s.fence_state=cell(why);
        s.hresult=error_cell(hr);
    }
public:
    explicit FenceLane(FenceRing& shared) noexcept : ring(shared) {}
    template<class Signal> void signal(GpuSubmission& s,Signal call) noexcept {
        if (!disabled && ring.broken()) { disabled=true; ++failures; }
        if (disabled) { s.fence_state=cell(FenceState::disabled); return; }
        if (!ring.push(last+1,s.job)) {
            ++overflows;
            s.fence_state=cell(FenceState::overflow);
            return;
        }
        s.fence_value=cell(++last);
        s.fence_state=cell(FenceState::ready);
        const int32_t hr=call(last);
        if (hr<0) fail(s,FenceState::signal_failed,hr);
    }
    // After the flush, so that nothing sits between Signal and Flush.
    template<class Notify> void watch(GpuSubmission& s,Notify call) noexcept {
        if (s.fence_state!=cell(FenceState::ready)) return;
        ring.arm(last);
        const int32_t hr=call(last);
        if (hr<0) fail(s,FenceState::notify_failed,hr);
    }
    template<class Emit> void harvest(Emit emit) noexcept { ring.harvest(emit); }
    template<class Emit> FenceTotals close(Emit emit) noexcept {
        disabled=true;
        const auto open=ring.leave(emit);
        return {open,overflows,failures,0};
    }
};

// Follows jobs through the staging ring of one WGC capture. Without open()
// nothing is recorded.
class GpuJobs {
public:
    static constexpr std::size_t ring=FrameSource::ring;
private:
    static inline std::atomic<uint64_t> issued{0};
    GpuSink sink=nullptr;
    Cell stream_=absent, generation_=absent, arm_=absent, fence_=absent;
    Cell copied_at=absent, copied_tick=absent;
    SampleState sample_=SampleState::no_copy;
    bool copied_now=false;
    unsigned pass_=1;
    std::array<JobRef,ring> slots{};
    uint64_t submitted_=0, attempts=0;

    // Build 35. A row's tick is not known before its wait ends. An early
    // submission is recorded under the tick it waits for, expected_tick there.
    static Cell current_tick() noexcept {
        if (!frame_active) return absent;
        return frame_active->tick!=absent ? frame_active->tick : frame_active->expected;
    }
    GpuEvent make(GpuKind kind) noexcept {
        GpuEvent e;
        if (frame_active) stream_=frame_active->stream; // Teardown can follow the last tick.
        e.kind=cell(kind);
        e.stream=stream_;
        e.tick=current_tick();
        e.generation=generation_;
        return e;
    }
    GpuEvent make(GpuKind kind,const JobRef& job) noexcept {
        auto e=make(kind);
        e.job=cell(job.id);
        e.submit_tick=job.tick;
        return e;
    }
    void discard(std::size_t slot,DiscardReason reason) noexcept {
        auto e=make(GpuKind::discard,slots[slot]);
        e.slot=cell(uint64_t{slot});
        e.result=cell(reason);
        sink(e);
    }
public:
    bool active() const noexcept { return sink!=nullptr; }
    // state is absent in the baseline arm.
    void open(GpuSink output,trial::GpuTrace arm,uint64_t generation,Cell state=absent,Cell hr=absent) noexcept {
        sink=output;
        arm_=cell(arm);
        generation_=cell(generation);
        fence_=state;
        auto e=make(GpuKind::open);
        e.arm=arm_;
        e.result=state;
        e.hresult=hr;
        sink(e);
    }
    void enter() noexcept { copied_now=false; }
    // Directly before the copy into the source texture.
    void copying(uint64_t now,SampleState sample) noexcept {
        if (!sink) return;
        copied_at=cell(now);
        copied_tick=current_tick();
        sample_=sample;
        copied_now=true;
    }
    GpuSubmission start(uint64_t now) noexcept {
        GpuSubmission s;
        s.job={issued.fetch_add(1,std::memory_order_relaxed)+1,current_tick()};
        s.entry=cell(now);
        if (fence_!=cell(FenceState::ready)) s.fence_state=fence_;
        return s;
    }
    void submitted(const GpuSubmission& s,std::size_t slot,uint64_t candidate,std::size_t pending) noexcept {
        if (!sink) return;
        auto e=make(GpuKind::submit,s.job);
        e.slot=cell(uint64_t{slot});
        e.begin=s.entry;
        e.end=s.flushed;
        e.hresult=s.hresult;
        e.candidate=cell(candidate);
        e.source_tick=copied_tick;
        e.previous_job=cell(slots[slot].id);
        e.pending=cell(uint64_t{pending});
        e.source_copy=copied_at;
        e.readback_copy=s.readback_copy;
        e.signal=s.signal;
        e.flush=s.flush;
        e.fence_value=s.fence_value;
        e.fence_state=s.fence_state;
        // An image that waited for a free slot was copied outside any sample.
        e.gpu_sample=cell(copied_now ? sample_ : SampleState::no_copy);
        slots[slot]=s.job;
        ++submitted_;
        sink(e);
    }
    void begin_pass(bool retry) noexcept { pass_=retry ? 2 : 1; attempts=0; }
    void begin_second() noexcept { pass_=3; attempts=0; }
    void mapped(std::size_t slot,uint64_t begin,uint64_t end,MapOutcome result,Cell hr=absent) noexcept {
        if (!sink) return;
        auto e=make(GpuKind::map,slots[slot]);
        e.slot=cell(uint64_t{slot});
        e.begin=cell(begin);
        e.end=cell(end);
        e.result=cell(result);
        e.hresult=hr;
        e.pass=cell(uint64_t{pass_});
        e.attempt=cell(++attempts);
        sink(e);
    }
    // Call before the ring advances. The older slots are dropped unread.
    void collected(std::size_t oldest,std::size_t older) noexcept {
        if (!sink) return;
        for (std::size_t i=0;i<older;++i) discard((oldest+i)%ring,DiscardReason::superseded);
    }
    void fence(const FenceNote& note) noexcept {
        if (!sink) return;
        auto e=make(GpuKind::fence,note.job);
        e.fence_value=cell(note.value);
        e.result=cell(note.result);
        if (note.result!=FenceResult::unobserved) {
            e.end=cell(note.observed);
            e.batch=cell(note.batch);
        }
        sink(e);
    }
    // now is the time of the read, absent if the sample was never read.
    void sampled(const GpuReading& r,Cell now=absent) noexcept {
        if (!sink) return;
        auto e=make(GpuKind::gpu,r.job);
        e.result=cell(r.state);
        e.end=now;
        e.hresult=r.hresult;
        e.polls=cell(r.polls);
        if (r.frequency || r.state==ReadState::disjoint || r.state==ReadState::invalid) {
            e.frequency=cell(r.frequency);
            for (std::size_t i=0;i<r.ticks.size();++i) e.ticks[i]=cell(r.ticks[i]);
        }
        sink(e);
    }
    void close(std::size_t oldest,std::size_t pending,const FenceTotals* totals=nullptr) noexcept {
        if (!sink) return;
        for (std::size_t i=0;i<pending;++i) discard((oldest+i)%ring,DiscardReason::closed);
        auto e=make(GpuKind::close);
        e.arm=arm_;
        e.jobs=cell(submitted_);
        if (totals) {
            e.outstanding=cell(totals->outstanding);
            e.overflow=cell(totals->overflow);
            e.failures=cell(totals->failures);
            e.abandoned=cell(totals->abandoned);
        }
        sink(e);
        sink=nullptr;
    }
};
} // namespace fr::perf
