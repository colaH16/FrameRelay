#pragma once
#include "compression_core.hpp"
#include "../common/wire.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fr41 {
struct Budget {
    unsigned goodput_mbps{}, reserve_mbps{};
    double bytes_per_us() const { return (0.70 * goodput_mbps - reserve_mbps) / 8; }
};

// In the order of Mode.
inline constexpr std::array<const char*,10> modes{"generate","raw","exact","verify","hevc422","hevc420",
                                                  "hevc420-8","vpl422","vpl420","vpl420-8"};
static_assert(modes.size()==static_cast<std::size_t>(Mode::Vpl420_8)+1);

// AC-161..163. Encoder and query details become report lines. Drops empty lines
// and accepts only a bounded set of printable "#" lines without a final newline.
inline constexpr std::size_t diagnostics_limit=256*1024;
inline bool clean_diagnostics(std::string& text) {
    std::string clean;
    bool good=text.size()<=diagnostics_limit, start=true;
    for(std::size_t i=0;good && i<text.size();++i) {
        const char c=text[i];
        if(c=='\n') { start=true; continue; }
        good=(c=='\t' || (c>=' ' && c<='~')) && (!start || c=='#');
        if(start && !clean.empty()) clean+='\n';
        start=false;
        clean+=c;
    }
    good=good && !clean.empty();
    if(good) text=std::move(clean); else text.clear();
    return good;
}

inline bool parse_test(std::wstring_view args, Options& opt, Budget& budget) {
    auto word = [&]() {
        auto start = args.find_first_not_of(L" \t");
        if (start == args.npos) return std::wstring_view{};
        args.remove_prefix(start);
        auto part = args.substr(0, args.find_first_of(L" \t"));
        args.remove_prefix(part.size());
        return part;
    };
    auto number = [](std::wstring_view s, unsigned& n) {
        if (s.empty() || s.size()>6) return false;
        n=0;
        for (auto c : s) {
            if (c<L'0' || c>L'9') return false;
            n=n*10+static_cast<unsigned>(c-L'0');
        }
        return true;
    };
    if (word()!=L"--compression-test") return false;
    constexpr std::array<std::wstring_view,modes.size()> names{
        L"generate",L"raw",L"exact",L"verify",L"hevc422",L"hevc420",
        L"hevc420-8",L"vpl422",L"vpl420",L"vpl420-8"};
    auto mode=word();
    unsigned i=0;
    while(i<modes.size() && names[i]!=mode) ++i;
    if(i==modes.size()) return false;
    opt.mode=static_cast<Mode>(i);
    auto color=word();
    opt.hdr=color==L"hdr";
    if (!opt.hdr && color!=L"sdr") return false;
    if (!number(word(),opt.seconds) || (opt.seconds!=10 && opt.seconds!=180) ||
        !number(word(),opt.adapter) || opt.adapter>31) return false;
    if (is_hdr_only(opt.mode) && !opt.hdr) return false;
    if (is_query(opt.mode) && opt.seconds!=10) return false;
    budget={};
    opt.candidate=-1;
    opt.pixels=false;
    auto speed=word();
    // AC-165/166. These options are deliberately outside the legacy grammar.
    if(speed==L"--mft") {
        unsigned n;
        if(!opt.hdr || (opt.mode!=Mode::Hevc420 && opt.mode!=Mode::Hevc420_8) ||
           !number(word(),n) || n>31) return false;
        opt.candidate=static_cast<int>(n);
        speed=word();
        if(speed==L"--pixels") {
            opt.pixels=true;
            return opt.seconds==10 && word().empty();
        }
    }
    if(speed.empty()) return true;
    if(is_query(opt.mode)) return false; // Nothing is encoded, so no rate applies.
    return number(speed,budget.goodput_mbps) && budget.goodput_mbps<=100000 &&
           number(word(),budget.reserve_mbps) && budget.reserve_mbps>0 &&
           budget.bytes_per_us()>0 && word().empty();
}

// AC-159/160. Rows are in output order. A coded frame may be emitted after
// another presentation index. Charge its bytes at completion, not at input.
struct Stats {
    using U64 = std::uint64_t;
    struct Scene { unsigned frames{}; U64 bytes{}; };
    std::array<Scene,5> scene{};
    U64 total{}, peak1{}, peak10{}, maxKey{};
    long long p50{}, p95{}, p99{}, maxLatency{}, end_us{};
    double maxQueue{}, tailQueue{}, worstFinishUs{};
    bool valid{}, complete{};
};
inline Stats summarize(const Options& opt, const std::vector<Row>& rows, Budget budget) {
    Stats s{};
    const auto count=opt.seconds*60u;
    if(is_query(opt.mode) || (opt.seconds!=180 && opt.seconds!=10) || rows.size()>count) return s;
    std::vector<bool> seen(count);
    std::vector<long long> latencies;
    std::size_t left1=0,left10=0;
    Stats::U64 b1=0,b10=0;
    const double rate=budget.bytes_per_us();
    for(const Row& r : rows) {
        if(r.index>=count || seen[r.index] || r.scene>=s.scene.size() ||
           r.due_us<0 || r.begin_us<0 || r.done_us<r.begin_us || r.done_us<r.due_us ||
           r.done_us<s.end_us || r.done_us>(opt.mode==Mode::Verify ? 5'400'000'000LL : 200'000'000LL) ||
           r.bytes>64u*1024*1024 || (!r.bytes && opt.mode!=Mode::Generate)) return {};
        seen[r.index]=true;
        ++s.scene[r.scene].frames;
        s.scene[r.scene].bytes+=r.bytes;
        s.total+=r.bytes;
        if(r.key) s.maxKey=std::max<Stats::U64>(s.maxKey,r.bytes);
        latencies.push_back(r.done_us-r.due_us);
        b1+=r.bytes;
        b10+=r.bytes;
        while(r.done_us-rows[left1].done_us>=1000000) b1-=rows[left1++].bytes;
        while(r.done_us-rows[left10].done_us>=10000000) b10-=rows[left10++].bytes;
        s.peak1=std::max(s.peak1,b1);
        s.peak10=std::max(s.peak10,b10);
        if(rate>0) {
            s.tailQueue=std::max(0.,s.tailQueue-rate*double(r.done_us-s.end_us))+r.bytes;
            s.maxQueue=std::max(s.maxQueue,s.tailQueue);
            s.worstFinishUs=std::max(s.worstFinishUs, double(r.done_us-r.due_us)+s.tailQueue/rate);
        }
        s.end_us=r.done_us;
    }
    if (!latencies.empty()) {
        std::sort(latencies.begin(),latencies.end());
        auto percentile=[&](unsigned pct){ return latencies[(latencies.size()*pct-1)/100]; };
        s.p50=percentile(50);
        s.p95=percentile(95);
        s.p99=percentile(99);
        s.maxLatency=latencies.back();
    }
    s.valid=true;
    s.complete=rows.size()==count && s.maxLatency<=500000;
    return s;
}
} // namespace fr41
