#pragma once
// AC-030. Numeric diagnostics only. The video thread never formats text or writes files.
#include <algorithm>
#include <chrono>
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

struct Bucket {
    Duration sleep, late, video_poll, acquire, submit, map, memcpy_time, audio, send;
    Duration gpu_copy, gpu_pack, gpu_readback;
    uint64_t acquired{}, submitted{}, collected{}, ring_full{}, map_busy{}, discarded{};
    uint64_t gpu_invalid{}, gpu_skipped{};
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
        durations([&](const char*,auto field) { (this->*field).merge(b.*field); });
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

enum class Mode { Waiting, Blocked, DXGI, WGC };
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
    void record(uint64_t at,uint64_t tick,Mode mode,const Bucket& b,uint64_t bytes) noexcept {
        if (row.ticks && (mode!=row.mode || at-origin-row.start_ns>=1'000'000'000))
            flush(at);
        if (!row.ticks) {
            row.stream=stream;
            row.mode=mode;
            row.index=++index;
            row.start_ns=at-origin;
        }
        ++row.ticks;
        if (tick>next) row.missed+=tick-next;
        next=tick+1;
        if (bytes) {
            if (b.collected) ++row.fresh;
            else ++row.repeats;
            row.video_bytes+=bytes;
        }
        row.data.merge(b);
    }
};

inline std::string csv_header() {
    std::string s="stream,row,start_ns,end_ns,mode,width,height,target_fps,color,format,ticks,missed_ticks,"
                  "fresh_sent,repeat_sent,video_bytes,acquired,submitted,collected,ring_full,map_busy,"
                  "discarded,gpu_invalid,gpu_skipped";
    Bucket::durations([&](const char* name,auto) {
        for (const char* suffix:{"_n","_mean_ns","_max_ns"}) { s+=','; s+=name; s+=suffix; }
    });
    return s+'\n';
}
inline std::string csv_row(const Row& r) {
    const auto& b=r.data;
    std::string s=std::to_string(r.stream.id);
    auto value=[&](uint64_t n) { s+=','; s+=std::to_string(n); };
    value(r.index); value(r.start_ns); value(r.end_ns);
    switch (r.mode) {
    case Mode::DXGI: s+=",DXGI"; break;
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
    Bucket::durations([&](const char*,auto field) {
        const auto& duration=b.*field;
        value(duration.count);
        if (duration.count) {
            value(duration.total/duration.count);
            value(duration.peak);
        } else s+=",,";
    });
    return s+'\n';
}
} // namespace fr::perf
