#include "../windows/compression_stats.hpp"
#include <cstdio>
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while(0)

int main() {
    using namespace fr41;
    // AC-156/157: explicit selection only, no mixed sender switches.
    Options o{};
    Budget b{};
    for (auto bad : {L"", L"--compression-test", L"--compression-test hevc hdr 10 0",
                     L"--compression-test raw hdr 10 0 --profile", L"--compression-test raw HDR 10 0",
                     L"--compression-test exact sdr -10 1", L"--compression-test verify sdr 10 32",
                     L"--compression-test generate hdr 180 0 500 350", L"--compression-test raw hdr 10 0 100",
                     L"--compression-test raw hdr 10 0 100 0", L"--port 42110 --compression-test raw hdr 10 0",
                     L"--compression-test raw hdr 10 0 42949672960 4"}) CHECK(!parse_test(bad,o,b));
    CHECK(parse_test(L"--compression-test hevc422 hdr 180 31",o,b));
    CHECK(o.mode==Mode::Hevc422 && o.hdr && o.adapter==31 && !b.goodput_mbps);
    CHECK(parse_test(L"\t--compression-test hevc420 sdr 10 0 600 20 ",o,b));
    CHECK(!o.hdr && o.mode==Mode::Hevc420 && o.seconds==10 && b.bytes_per_us()==50);
    // AC-159/160: exact sliding windows, finite queue, and interleaved output.
    std::vector<Row> rows;
    for(unsigned i=0;i<600;i++) {
        long long us=i*1000000LL/60;
        rows.push_back({i,i/120,50000,i%60==0,us,us,us+1000});
    }
    auto s=summarize(o,rows,b);
    CHECK(s.valid && s.complete && s.total==30000000 && s.peak1==3000000 && s.peak10==s.total);
    CHECK(s.p50==1000 && s.p99==1000 && s.maxKey==50000 && s.maxQueue==50000 && s.worstFinishUs==2000);
    CHECK(s.scene[3].frames==120 && s.scene[3].bytes==6000000);
    CHECK(summarize(o,rows,{10,6}).worstFinishUs>500000);
    rows.back().done_us+=500000;
    CHECK(!summarize(o,rows,b).complete);
    rows.pop_back();
    CHECK(!summarize(o,rows,b).complete);
    rows[99].index=0;
    CHECK(!summarize(o,rows,b).valid);
    rows[99].index=99;
    rows[1].done_us=rows[2].done_us;
    std::swap(rows[1],rows[2]);
    CHECK(summarize(o,rows,b).valid);
    rows[1].scene=5;
    CHECK(!summarize(o,rows,b).valid);
    rows[1].scene=0;
    rows[1].bytes=0;
    CHECK(!summarize(o,rows,b).valid);
    return 0;
}
