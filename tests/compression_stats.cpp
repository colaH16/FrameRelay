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
    // AC-165/166/168. No implicit switching, timing or fallback in a pixel check.
    CHECK(parse_test(L"--compression-test hevc420 hdr 10 0 --mft 1 --pixels",o,b));
    CHECK(o.pixels && o.candidate==1 && !b.goodput_mbps);
    CHECK(parse_test(L"--compression-test hevc420-8 hdr 180 1 --mft 0 600 20",o,b));
    CHECK(!o.pixels && o.candidate==0 && b.reserve_mbps==20);
    CHECK(parse_test(L"--compression-test hevc420 hdr 10 0 --mft 31",o,b) && o.candidate==31);
    CHECK(parse_test(L"--compression-test hevc420 hdr 10 0",o,b) && o.candidate==-1 && !o.pixels);
    for(auto bad : {L"--compression-test hevc420 hdr 10 0 --mft",
                    L"--compression-test hevc420 hdr 10 0 --mft 32",
                    L"--compression-test hevc420 hdr 10 0 --mft -1",
                    L"--compression-test hevc420 hdr 10 0 --pixels",
                    L"--compression-test hevc420 sdr 10 0 --mft 0",
                    L"--compression-test vpl420 hdr 10 0 --mft 0",
                    L"--compression-test hevc422 hdr 10 0 --mft 1",
                    L"--compression-test raw hdr 10 0 --mft 1",
                    L"--compression-test hevc420 hdr 180 0 --mft 0 --pixels",
                    L"--compression-test hevc420 hdr 10 0 --mft 0 --pixels 500 20",
                    L"--compression-test hevc420 hdr 10 0 --mft 0 --mft 1"})
        CHECK(!parse_test(bad,o,b));
    // AC-161..164: new modes need their exact name, PQ, and no rates for a query.
    for (auto bad : {L"--compression-test hevc420-8 sdr 10 0", L"--compression-test hevc420-10 hdr 10 0",
                     L"--compression-test hevc422-8 hdr 10 0", L"--compression-test hevc420 -8 hdr 10 0",
                     L"--compression-test HEVC420-8 hdr 10 0", L"--compression-test hevc420-8 hdr 60 0",
                     L"--compression-test hevc420-8 hdr 10 32", L"--compression-test hevc420-8 hdr 10 0 100",
                     L"--compression-test vpl hdr 10 0", L"--compression-test vpl422-8 hdr 10 0",
                     L"--compression-test vpl422 sdr 10 0", L"--compression-test vpl420 sdr 10 0",
                     L"--compression-test vpl420-8 sdr 10 0", L"--compression-test vpl422 hdr 180 0",
                     L"--compression-test vpl420-8 hdr 180 0", L"--compression-test vpl422 hdr 10",
                     L"--compression-test vpl422 hdr 10 32", L"--compression-test vpl420 hdr 10 0 600 20",
                     L"--compression-test vpl420-8 hdr 10 0 0", L"--compression-test vpl422 hdr 10 0 --profile"})
        CHECK(!parse_test(bad,o,b));
    CHECK(parse_test(L"--compression-test hevc420-8 hdr 180 1 600 20",o,b));
    CHECK(o.mode==Mode::Hevc420_8 && o.hdr && o.seconds==180 && o.adapter==1 && b.bytes_per_us()==50);
    CHECK(is_hevc(o.mode) && is_8bit(o.mode) && !is_query(o.mode));
    const struct { const wchar_t* args; Mode mode; const char* name; bool eight; } queries[]{
        {L"--compression-test vpl422 hdr 10 0",Mode::Vpl422,"vpl422",false},
        {L"--compression-test vpl420 hdr 10 31",Mode::Vpl420,"vpl420",false},
        {L"--compression-test vpl420-8 hdr 10 2 ",Mode::Vpl420_8,"vpl420-8",true}};
    for (const auto& q : queries) {
        CHECK(parse_test(q.args,o,b) && o.mode==q.mode && o.hdr && !b.goodput_mbps);
        CHECK(std::string_view(modes[static_cast<unsigned>(o.mode)])==q.name);
        CHECK(is_query(o.mode) && !is_hevc(o.mode) && is_8bit(o.mode)==q.eight);
        // A query never yields a valid or complete timed result.
        const auto none=summarize(o,{},b);
        CHECK(!none.valid && !none.complete);
    }
    CHECK(!is_8bit(Mode::Hevc420) && !is_hdr_only(Mode::Hevc422) && !is_hdr_only(Mode::Hevc420));
    // Every name in the report is also the name on the command line.
    for (unsigned i=0;i<modes.size();++i) {
        const std::string name=modes[i];
        const std::wstring args=L"--compression-test "+std::wstring(name.begin(),name.end())+L" hdr 10 0";
        CHECK(parse_test(args,o,b) && o.mode==static_cast<Mode>(i));
    }
    // Diagnostics keep the report parsable whatever newline convention is used.
    std::string text="\n# a\t1\n\n# b\t-2147024809\n";
    CHECK(clean_diagnostics(text) && text=="# a\t1\n# b\t-2147024809");
    CHECK(clean_diagnostics(text) && text=="# a\t1\n# b\t-2147024809");
    for (const char* bad : {"","\n\n","index\t1","# a\n0\t0\t1","# a\r\n# b","# \x01","# \xC3\xA9"}) {
        text=bad;
        CHECK(!clean_diagnostics(text) && text.empty());
    }
    text="#"+std::string(diagnostics_limit,'x');
    CHECK(!clean_diagnostics(text));
    text.assign(diagnostics_limit,'#');
    CHECK(clean_diagnostics(text) && text.size()==diagnostics_limit);

    CHECK(parse_test(L"--compression-test hevc420 sdr 10 0 600 20",o,b));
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
