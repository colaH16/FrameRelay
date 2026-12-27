// AC-037 / AC-038. No GPU, desktop or WinRT required.
#include "../windows/profile.hpp"
#include <cstdlib>
#include <iostream>
#include <string>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << '\n'; std::abort(); } } while(false)

using namespace fr::trial;
// AC-090. Run the old and new forms through the same command parser.
static void wgc_options() {
    for (auto cmd : {L"", L"--self-test", L"--profile", L"--profile --frame-trace",
                     L"--profile --gpu-trace fence --frame-trace",
                     L"--profile --probe-wgc --frame-trace"}) {
        const auto original=parse(cmd);
        CHECK(!original.invalid && !original.wgcTrace);
    }
    for (std::wstring prefix : {L"--profile", L"--profile --send-buffer-mib 256 --retry-readback",
                                L"--retry-readback-delayed --profile --wgc-12ms --send-buffer-mib 128",
                                L"--profile --wgc-default", L"--profile --wgc-pool3"}) {
        const auto base=parse(prefix+L" --gpu-trace baseline --frame-trace");
        const auto wgc=parse(prefix+L" --wgc-trace --gpu-trace baseline --frame-trace");
        CHECK(!base.invalid && !base.wgcTrace && base.gpuTrace==GpuTrace::baseline);
        CHECK(!wgc.invalid && wgc.wgcTrace && wgc.profile && wgc.frameTrace);
        CHECK(wgc.gpuTrace==base.gpuTrace && wgc.mode==base.mode && wgc.probe==Probe::off);
        CHECK(wgc.sendBufferMib==base.sendBufferMib && wgc.retryReadback==base.retryReadback &&
              wgc.retryReadbackDelayed==base.retryReadbackDelayed);
    }
    for (auto cmd : {
        L"--wgc-trace", L"--profile --wgc-trace", L"--profile --wgc-trace --frame-trace",
        L"--wgc-trace --gpu-trace baseline --frame-trace",
        L"--self-test --wgc-trace --gpu-trace baseline --frame-trace",
        L"--profile --wgc-trace --gpu-trace baseline",
        L"--profile --wgc-trace --gpu-trace fence --frame-trace",
        L"--profile --wgc-trace --wgc-trace --gpu-trace baseline --frame-trace",
        L"--profile --probe-wgc --wgc-trace --gpu-trace baseline --frame-trace",
        L"--profile --probe-none --wgc-trace --gpu-trace baseline --frame-trace",
        L"--profile --gpu-trace baseline --wgc-trace --frame-trace",
        L"--profile --gpu-trace baseline --frame-trace --wgc-trace",
        L"--wgc-trace --profile --gpu-trace baseline --frame-trace",
        L"--profile --wgc-trace --retry-readback --gpu-trace baseline --frame-trace",
        L"--profile --wgc-trace --send-buffer-mib 256 --gpu-trace baseline --frame-trace",
        L"--profile --wgc-trace --gpu-trace baseline --frame-trace --retry-readback",
        L"--profile --wgc-trace --gpu-trace baseline --frame-trace ",
        L"--profile --wgc-trace  --gpu-trace baseline --frame-trace",
        L"--profile  --wgc-trace --gpu-trace baseline --frame-trace",
        L"--profile--wgc-trace --gpu-trace baseline --frame-trace",
        L"--profile --wgc-traces --gpu-trace baseline --frame-trace",
        L"--profile --wgc-trace=1 --gpu-trace baseline --frame-trace"}) {
        const auto bad=parse(cmd);
        CHECK(bad.invalid && !bad.profile && !bad.frameTrace && !bad.wgcTrace && bad.gpuTrace==GpuTrace::off);
    }
    std::wstring repeated=L"--profile";
    for (int i=0;i<200'000;++i) repeated+=L" --wgc-trace";
    CHECK(parse(repeated+L" --gpu-trace baseline --frame-trace").invalid);
}

int main() {
    wgc_options();
    CHECK(!parse(L"").profile && !parse(L"").invalid);
    CHECK(parse(L"").mode==Mode::interval8);
    CHECK(parse(L"--profile").profile && parse(L"--profile").mode==Mode::interval8);
    CHECK(parse(L"--profile --wgc-default").mode==Mode::normal);
    CHECK(parse(L"--profile --wgc-8ms").mode==Mode::interval8);
    CHECK(parse(L"--profile --wgc-pool3").mode==Mode::pool3);
    CHECK(parse(L"--profile --wgc-8ms --wgc-pool3").invalid);
    CHECK(parse(L"--wgc-pool3").invalid);
    CHECK(parse(L"--profile --wgc8ms").invalid);
    CHECK(parse(L"--profile --unknown").invalid);

    CHECK(!parse(L"").sendBufferMib && !parse(L"--profile").sendBufferMib);
    CHECK(parse(L"--profile --send-buffer-mib 32").sendBufferMib==32);
    CHECK(parse(L"--profile --send-buffer-mib 128").sendBufferMib==128);
    const auto large=parse(L"--profile --wgc-12ms --send-buffer-mib 256");
    CHECK(large.profile && !large.invalid && large.mode==Mode::interval12 && large.sendBufferMib==256);
    for (auto s : {L"--send-buffer-mib 32", L" --send-buffer-mib 32", L"--profile --send-buffer-mib",
                   L"--profile --send-buffer-mib ", L"--profile --send-buffer-mib 64",
                   L"--profile --send-buffer-mib 032", L"--profile --send-buffer-mib -32",
                   L"--profile --send-buffer-mib 32 ", L"--profile --send-buffer-mib=32",
                   L"--profile --send-buffer-mib 4294967328", L"--self-test --send-buffer-mib 32",
                   L"--profile --send-buffer-mib 32 --send-buffer-mib 32",
                   L"--profile --send-buffer-mib 32 --wgc-8ms", L"--profile --bad --send-buffer-mib 32"}) {
        const auto bad=parse(s);
        CHECK(bad.invalid && !bad.profile && !bad.sendBufferMib);
    }

    // AC-043. Standalone opt-in only. A failed readback must rebuild the session.
    const auto trial=parse(L"--profile --wgc-12ms");
    CHECK(trial.profile && !trial.invalid && trial.mode==Mode::interval12 && trial.probe==Probe::off);
    CHECK(parse(L"--wgc-12ms").invalid);
    CHECK(parse(L"--profile --wgc-12ms --probe-wgc").invalid);
    CHECK(parse(L"--profile --wgc-8ms --wgc-12ms").invalid);
    CHECK(requested_interval(Mode::interval12)==120000 && requested_interval(Mode::interval8)==80000);
    CHECK(requested_interval(Mode::pool3)==0 && requested_interval(Mode::normal)==0);
    CHECK(readback(120000,80000)==Status::mismatch && readback(120000,120000)==Status::applied);
    for (auto mode : {Mode::normal, Mode::pool3, Mode::interval8, Mode::interval12}) {
        for (auto result : {Status::applied, Status::failed, Status::unsupported, Status::mismatch}) {
            int attempts=0, resets=0;
            auto c=start(mode,[&](Mode attempt, Config& actual) {
                CHECK(attempts==resets);
                ++attempts;
                CHECK(actual.pool==(attempt==Mode::pool3 ? 3u : 2u));
                CHECK(actual.interval==-1);
                if (attempt!=Mode::normal) {
                    actual.interval=requested_interval(attempt);
                    if (result==Status::failed) throw 1;
                    return result;
                }
                return Status::applied;
            },[&] { ++resets; });
            const bool fallback=mode!=Mode::normal && result!=Status::applied;
            CHECK(attempts==(fallback?2:1) && resets==(fallback?1:0));
            CHECK(c.mode==mode && c.status==(mode==Mode::normal?Status::baseline:result));
            CHECK(c.pool==(mode==Mode::pool3 && !fallback ? 3u:2u));
            if (fallback) CHECK(c.interval==-1);
        }
    }
    int retries=0;
    try {
        start(Mode::pool3, [](Mode,Config&)->Status { throw 42; }, [&]{++retries;});
        CHECK(false);
    } catch(int e) { CHECK(e==42 && retries==1); }

    fr::perf::Bucket b{};
    b.config={Mode::interval8,Status::applied,2,interval8};
    Arrivals gaps;
    uint64_t now=1;
    gaps.add(now);
    for (auto ms : {4,5,10,15,17,20}) gaps.add(now+=ms*1'000'000);
    gaps.drain(b.callback_intervals);
    gaps.drain(b.callback_intervals);
    for (auto n:b.callback_intervals) CHECK(n==1);
    uint64_t prev=0;
    b.observe_stamp(10,1099,prev);
    b.observe_stamp(13,1299,prev);
    CHECK(!prev && b.future.count==1 && b.future.total==1);
    b.observe_stamp(14,1500,prev);
    CHECK(!b.frame_interval.count);
    b.observe_stamp(15,1600,prev);
    b.observe_stamp(0,1700,prev);
    CHECK(!prev && b.zero_stamp==1 && b.timestamp_missing==2);
    CHECK(b.frame_interval.count==1 && b.frame_interval.total==100);
    b.held.add(900);
    fr::perf::Row r{};
    r.data.merge(b); r.data.merge(b);
    r.mode=fr::perf::Mode::WGC;
    const auto text=fr::perf::csv_row(r), hdr=fr::perf::csv_header();
    CHECK(text.find(",1,2,2,80000,2,2,2,2,2,2,2,900,900,2,1,1,2,0,0,0,")!=std::string::npos);
    CHECK(std::count(text.begin(),text.end(),',')==std::count(hdr.begin(),hdr.end(),','));
    r.data.config={Mode::interval12,Status::applied,2,120000};
    CHECK(fr::perf::csv_row(r).find(",3,2,2,120000,")!=std::string::npos);
    r.mode=fr::perf::Mode::DXGI;
    CHECK(fr::perf::csv_row(r).find(std::string(20,',')+"0,")!=std::string::npos);
}
