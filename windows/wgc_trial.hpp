#pragma once
// AC-037. Process-local. Set once in wWinMain before starting any worker.
#include "../common/port.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace fr::trial {
enum class Mode { normal, interval8, pool3, interval12 };
enum class Probe { off, none, wgc };
// Values are written to the GPU trace.
enum class GpuTrace { off, baseline, fence };
inline Mode requested = Mode::interval8;
inline Probe probe = Probe::off;
inline GpuTrace gpu_trace = GpuTrace::off;

struct Options {
    bool profile{}, invalid{};
    Mode mode=Mode::interval8;
    Probe probe=Probe::off;
    uint32_t sendBufferMib{}; // Zero leaves Windows send buffering automatic.
    bool retryReadback{};
    bool retryReadbackDelayed{};
    bool retryReadbackDelayed4ms{};
    bool retryReadbackPair4ms{}; // At most one retry option.
    bool wgcEarlySubmit{}; // Only together with retryReadbackPair4ms.
    bool wgcEarlyFollowup{}; // Only together with wgcEarlySubmit.
    bool frameTrace{};
    GpuTrace gpuTrace{}; // Only together with frameTrace.
    bool wgcTrace{}; // Only immediately before the baseline GPU trace.
    bool earlyWindowTrace{}; // Only with wgcEarlySubmit, before the fence GPU trace.
    uint16_t portOverride{}; // Zero uses the stored setting. Never persisted.
};
constexpr Options parse_trial(std::wstring_view args) noexcept {
    // AC-076. Once, as the last option of an otherwise valid profile command.
    // Only a first occurrence at the very end passes, so this recurses once.
    constexpr std::wstring_view frames=L" --frame-trace";
    if (const auto at=args.find(L"--frame-trace"); at!=args.npos) {
        if (!at || at-1+frames.size()!=args.size() || !args.ends_with(frames))
            return {false,true};
        // Build 28. Once, directly before the frame trace option. Anything
        // after the first occurrence other than one exact value is rejected.
        // Everywhere else the option is unknown and therefore invalid.
        auto rest=args.substr(0,at-1);
        auto gpu=GpuTrace::off;
        if (const auto first=rest.find(L"--gpu-trace"); first!=rest.npos) {
            const auto option=rest.substr(first);
            if (option==L"--gpu-trace baseline") gpu=GpuTrace::baseline;
            else if (option==L"--gpu-trace fence") gpu=GpuTrace::fence;
            if (gpu==GpuTrace::off || !first || rest[first-1]!=L' ') return {false,true};
            rest=rest.substr(0,first-1);
        }
        // AC-090. Only the final token of the remaining live profile command.
        // A duplicate or misplaced flag is unknown to the prefix parser.
        constexpr std::wstring_view wgc=L" --wgc-trace";
        const bool observe=gpu==GpuTrace::baseline && rest.ends_with(wgc);
        if (observe) rest.remove_suffix(wgc.size());
        // AC-137. The same position before the fence trace, and only in a launch
        // that submits early. Anywhere else it is unknown and therefore invalid.
        constexpr std::wstring_view early=L" --early-window-trace";
        const bool window=gpu==GpuTrace::fence && rest.ends_with(early);
        if (window) rest.remove_suffix(early.size());
        auto options=parse_trial(rest);
        if (!options.profile || (gpu!=GpuTrace::off && options.probe!=Probe::off)) return {false,true};
        // Build 32 allows either GPU trace with a 4 ms retry, but not the WGC trace.
        if ((options.retryReadbackDelayed4ms || options.retryReadbackPair4ms) && observe) return {false,true};
        // AC-148. A follow-up would end the window of the first submission.
        if (window && (!options.wgcEarlySubmit || options.wgcEarlyFollowup)) return {false,true};
        options.earlyWindowTrace=window;
        options.frameTrace=true;
        options.gpuTrace=gpu;
        options.wgcTrace=observe;
        return options;
    }
    // AC-073/080. Valid alone, or once at either end of a live profile command.
    // The send buffer split below also allows it directly before that option.
    constexpr std::wstring_view retry=L"--retry-readback", late=L"--retry-readback-delayed";
    constexpr std::wstring_view late4=L"--retry-readback-delayed-4ms", pair4=L"--retry-readback-pair-4ms";
    // Build 35. The modifier exists only directly behind its retry option, as one
    // name. A duplicate or any other position is unknown and therefore invalid.
    constexpr std::wstring_view early4=L"--retry-readback-pair-4ms --wgc-early-submit";
    // AC-143/151. The same rule for the follow-up, directly behind early submission.
    constexpr std::wstring_view follow4=L"--retry-readback-pair-4ms --wgc-early-submit --wgc-early-followup";
    // Reject duplicates before recursing, so input length never sets the depth.
    // All retry names start the same way, so this also rejects using them together.
    if (const auto at=args.find(retry);
        at!=args.npos && args.find(retry,at+retry.size())!=args.npos)
        return {false,true};
    for (const auto name:{follow4,early4,retry,late,late4,pair4}) { // The longer name first.
        const auto size=name.size();
        const bool longer=args.size()>size;
        const bool first=longer && args.starts_with(name) && args[size]==L' ';
        const bool last=longer && args.ends_with(name) && args[args.size()-size-1]==L' ';
        if (args!=name && !first && !last) continue;
        Options options;
        if (first || last) {
            options=parse_trial(first ? args.substr(size+1) : args.substr(0,args.size()-size-1));
            if (!options.profile || options.probe!=Probe::off) return {false,true};
        }
        options.retryReadback=name==retry;
        options.retryReadbackDelayed=name==late;
        options.retryReadbackDelayed4ms=name==late4;
        options.wgcEarlyFollowup=name==follow4;
        options.wgcEarlySubmit=name==early4 || name==follow4;
        options.retryReadbackPair4ms=name==pair4 || options.wgcEarlySubmit;
        return options;
    }
    // The send buffer option is last and can follow any one profile trial.
    constexpr std::wstring_view flag=L" --send-buffer-mib ";
    if (const auto at=args.find(flag); at!=args.npos) {
        const auto value=args.substr(at+flag.size());
        const uint32_t mib=value==L"32" ? 32 : value==L"128" ? 128 : value==L"256" ? 256 : 0;
        auto options=parse_trial(args.substr(0,at));
        if (!mib || !options.profile) return {false,true};
        options.sendBufferMib=mib;
        return options;
    }
    if (args == L"--profile") return {true, false, Mode::interval8};
    if (args == L"--profile --wgc-default") return {true, false, Mode::normal};
    if (args == L"--profile --probe-none") return {true, false, Mode::interval8, Probe::none};
    if (args == L"--profile --probe-wgc") return {true, false, Mode::interval8, Probe::wgc};
    if (args == L"--profile --wgc-8ms") return {true, false, Mode::interval8};
    if (args == L"--profile --wgc-12ms") return {true, false, Mode::interval12};
    if (args == L"--profile --wgc-pool3") return {true, false, Mode::pool3};
    // Never silently run an ambiguous trial as a valid measurement.
    return {false, !args.empty() && args!=L"--self-test", Mode::interval8};
}
// AC-126. Extract exactly one standalone --port N before applying the
// unchanged diagnostic grammar. Never interpret a decorated self-test as a
// live sender. Keep the ordinary no-override path allocation-free.
constexpr Options parse(std::wstring_view args) {
    constexpr std::wstring_view flag=L"--port ";
    const auto at=args.find(flag);
    if (at==args.npos) return parse_trial(args);
    if (args.front()==L' ' || (at && args[at-1]!=L' ') || args.find(flag,at+flag.size())!=args.npos ||
        args.find(L"--self-test")!=args.npos)
        return {false,true};
    const auto value=at+flag.size(), end=args.find(L' ',value);
    const auto number=fr::parse_port(args.substr(value,end-value));
    // Do not split a switch from its value or a required adjacent modifier.
    const auto suffix=end==args.npos ? std::wstring_view{} : args.substr(end+1);
    if (!number || (end!=args.npos && !suffix.starts_with(L"--")) ||
        suffix.starts_with(L"--wgc-early-submit") || suffix.starts_with(L"--wgc-early-followup"))
        return {false,true};
    Options options;
    if (at==0) {
        if (end!=args.npos) options=parse_trial(suffix);
    } else if (end==args.npos) {
        options=parse_trial(args.substr(0,at-1));
    } else {
        const auto prefix=args.substr(0,at);
        if (prefix.ends_with(L"--wgc-trace ") || prefix.ends_with(L"--early-window-trace ") ||
            prefix.ends_with(L"--gpu-trace baseline ") || prefix.ends_with(L"--gpu-trace fence ")) return {false,true};
        std::wstring rest(prefix);
        rest.append(suffix);
        options=parse_trial(rest);
    }
    if (!options.invalid) options.portOverride=number;
    return options;
}
enum class Status : unsigned {
    absent, baseline, applied, unsupported, mismatch, failed
};
struct Config {
    Mode mode{};
    Status status{};
    unsigned pool{};
    int64_t interval = -1; // Readback, 100 ns units. Negative means unknown.
    bool operator==(const Config&) const = default;
};
constexpr int64_t interval8 = 80'000;
constexpr int64_t requested_interval(Mode mode) noexcept {
    return mode==Mode::interval12 ? 120'000 : mode==Mode::interval8 ? interval8 : 0;
}
constexpr Status readback(int64_t wanted, int64_t actual) noexcept {
    return wanted && actual!=wanted ? Status::mismatch : Status::applied;
}

// setup builds a fresh pool and session. A failed trial must never be reused
// for the control. Let ordinary startup errors reach existing capture guards.
template<class Setup, class Reset>
Config start(Mode mode, Setup setup, Reset reset) {
    Config c{mode, Status::baseline, 2};
    if (mode != Mode::normal) {
        c.pool = mode == Mode::pool3 ? 3 : 2;
        try {
            c.status = setup(mode, c);
            if (c.status == Status::applied) return c;
        } catch (...) { c.status = Status::failed; }
        reset();
        c.pool = 2;
        c.interval = -1;
    }
    setup(Mode::normal, c);
    return c;
}

// AC-038. The callback never holds a reference to a row, capture or writer.
constexpr std::size_t bins = 6;
using Counts = std::array<uint64_t, bins>;
constexpr std::size_t bin(uint64_t ns) noexcept {
    return ns < 5'000'000 ? 0 : ns < 10'000'000 ? 1 : ns < 15'000'000 ? 2 :
           ns < 17'000'000 ? 3 : ns < 20'000'000 ? 4 : 5;
}
struct Arrivals {
    std::atomic<uint64_t> previous{};
    std::array<std::atomic<uint64_t>, bins> counts{};
    void add(uint64_t now) noexcept {
        const auto last=previous.exchange(now,std::memory_order_relaxed);
        if (last && now>last)
            counts[bin(now-last)].fetch_add(1,std::memory_order_relaxed);
    }
    void drain(Counts& dst) noexcept {
        for (std::size_t i=0;i<bins;++i)
            dst[i]+=counts[i].exchange(0,std::memory_order_relaxed);
    }
};
} // namespace fr::trial
