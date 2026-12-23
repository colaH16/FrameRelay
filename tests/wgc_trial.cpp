// AC-037 / AC-038. No GPU, desktop or WinRT required.
#include "../windows/profile.hpp"
#include <cstdlib>
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << '\n'; std::abort(); } } while(false)

using namespace fr::trial;
int main() {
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

    for (auto mode : {Mode::normal, Mode::pool3, Mode::interval8}) {
        for (auto result : {Status::applied, Status::failed, Status::unsupported, Status::mismatch}) {
            int attempts=0, resets=0;
            auto c=start(mode,[&](Mode attempt, Config& actual) {
                CHECK(attempts==resets);
                ++attempts;
                CHECK(actual.pool==(attempt==Mode::pool3 ? 3u : 2u));
                CHECK(actual.interval==-1);
                if (attempt!=Mode::normal) {
                    actual.interval=interval8;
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
    r.mode=fr::perf::Mode::DXGI;
    CHECK(fr::perf::csv_row(r).find(std::string(20,',')+"0,")!=std::string::npos);
}
