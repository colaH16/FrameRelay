// AC-073/074. Drives the production retry policy and its diagnostics without
// Windows or a GPU.
#include "../windows/automatic.hpp"
#include "../windows/profile.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << ": " #x "\n"; std::abort(); } } while(false)

using fr::readback::Outcome;
using fr::readback::guard_ns;

namespace {
// Same ring, pass and collection code as Capture. Only Map is simulated.
struct Fake {
    static constexpr std::size_t capacity=4;
    static inline int last_id=0, error_id=0;
    static inline std::size_t discarded=0;
    static inline bool produce=true;
    static inline std::set<int> done;
    static inline std::vector<int> mapped;

    std::array<int,capacity> slots{};
    std::size_t oldest=0, pending=0;
    fr::readback::Pass pass;

    Fake()=default;
    explicit Fake(void*) {}
    uint32_t width() const { return 3440; }
    uint32_t height() const { return 1440; }
    bool hdr() const { return true; }
    bool source_current() const { return true; }
    void set_packed420(bool) {}
    bool collect(std::vector<uint8_t>& out,std::size_t count) {
        return fr::readback::collect_newest(oldest,pending,count,capacity,
            [&](std::size_t slot,std::size_t older) {
                const int id=slots[slot];
                mapped.push_back(id);
                if (id==error_id) throw automatic::CaptureError("Map failed",0x887A0005u);
                if (!done.contains(id)) return false;
                out.assign(1,static_cast<uint8_t>(id));
                discarded+=older;
                return true;
            });
    }
    void next(std::vector<uint8_t>& out) {
        pass.begin();
        bool submitted=false;
        if (produce && pending<capacity) {
            slots[(oldest+pending++)%capacity]=++last_id;
            submitted=true;
        }
        const bool fresh=collect(out,pending);
        pass.finish(fresh,pending,submitted);
    }
    const fr::readback::Pass& readback_pass() const { return pass; }
    bool retry_readback(std::vector<uint8_t>& out) {
        const auto count=pass.take();
        return count && collect(out,count);
    }
};

std::array<fr::perf::Row,4> rows{};
std::size_t row_count=0;
void sink(const fr::perf::Row& row) noexcept { rows.at(row_count++)=row; }

// The twelve appended columns, including the preceding comma.
std::string tail(const std::string& line) {
    auto at=line.size();
    for (int i=0;i<12;++i) at=line.rfind(',',at-1);
    return line.substr(at);
}

void options() {
    using fr::trial::Mode;
    using fr::trial::parse;
    CHECK(!fr::readback::requested && !parse(L"").retryReadback && !parse(L"--profile").retryReadback);
    const auto plain=parse(L"--retry-readback");
    CHECK(plain.retryReadback && !plain.profile && !plain.invalid && plain.mode==Mode::interval8);
    for (auto s:{L"--profile --send-buffer-mib 256 --retry-readback",
                 L"--profile --retry-readback --send-buffer-mib 256",
                 L"--retry-readback --profile --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.retryReadback && o.profile && !o.invalid && o.sendBufferMib==256);
    }
    const auto trial=parse(L"--profile --wgc-12ms --retry-readback");
    CHECK(trial.retryReadback && trial.profile && trial.mode==Mode::interval12);
    for (auto s:{L" --retry-readback",L"--retry-readback ",L"--retry-readbacks",L"--retry-readback=1",
                 L"--retry-readback --retry-readback",L"--retry-readback --profile --retry-readback",
                 L"--profile --retry-readback --send-buffer-mib 256 --retry-readback",
                 L"--retry-readback --send-buffer-mib 256",L"--self-test --retry-readback",
                 L"--retry-readback --self-test",L"--profile --probe-none --retry-readback",
                 L"--profile --probe-wgc --retry-readback --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.retryReadback && !o.profile);
    }
    // Several megabytes of duplicates must not deepen the recursion.
    std::wstring repeated;
    for (int i=0;i<200'000;++i) repeated+=L" --retry-readback";
    for (const auto& s:{repeated.substr(1),L"--profile"+repeated,
                        repeated.substr(1)+L" --profile",
                        L"--profile"+repeated+L" --send-buffer-mib 256"}) {
        const auto o=parse(s);
        CHECK(o.invalid && !o.retryReadback && !o.profile);
    }
}

void policy() {
    using namespace fr::readback;
    static_assert(active(true,60) && !active(false,60) && !active(true,59) && !active(true,120));
    static_assert(guard_ns==10'000'000);
    static_assert(has_slack(10,10'000'010) && has_slack(10,10'000'011) && !has_slack(10,10'000'009));
    static_assert(!has_slack(10,10) && !has_slack(11,10));
    static_assert(attempted(Outcome::success) && attempted(Outcome::busy) && attempted(Outcome::error));
    static_assert(!attempted(Outcome::deadline) && !attempted(Outcome::no_prior) &&
                  !attempted(Outcome::fresh) && !attempted(Outcome::unavailable));
}

void capture() {
    using namespace automatic;
    using Ids=std::vector<int>;
    constexpr uint64_t ms=1'000'000;
    const Target a{101,1}, b{102,2};
    Selector live;
    Target focus=a;
    uint64_t ns=0;
    auto select=[&] { return live.update(Scene::Fullscreen,focus,true,ns); };
    Video<Fake> video(std::make_unique<Fake>(),false);
    Ids first;
    Outcome outcome{};
    bool sent=false;
    // Same order as capture_loop: poll, audio, retry, final source check.
    auto tick=[&](uint64_t at,auto audio,uint64_t slack=10'000'000) {
        ns=at*ms;
        Fake::mapped.clear();
        CHECK(video.poll(live,select,ns,false)==Result::Picture);
        first=std::exchange(Fake::mapped,{});
        audio();
        const auto due=ns+16*ms;
        outcome=video.retry_readback(due,ns,[&] { return due-slack; });
        sent=outcome!=Outcome::error && video.matches(live,select);
    };
    auto silent=[] {};
    auto image=[&] { return video.image.empty() ? 0 : int(video.image[0]); };

    // A fresh normal pass never retries.
    Fake::done={1};
    tick(1,silent);
    CHECK(outcome==Outcome::fresh && sent && image()==1 && Fake::mapped.empty());
    // This tick's submission is excluded, even if it finishes during audio.
    tick(17,[] { Fake::done={2}; });
    CHECK(outcome==Outcome::no_prior && sent && image()==1 && Fake::mapped.empty());
    Fake::done.clear();
    tick(34,[] { Fake::done={2,3}; });
    CHECK(first==Ids({3,2}) && Fake::mapped==Ids({2}));
    CHECK(outcome==Outcome::success && sent && image()==2 && video.driver->pending==1);
    // Once only per normal pass.
    CHECK(video.retry_readback(100*ms,ns,[] { return uint64_t{0}; })==Outcome::no_prior);
    CHECK(Fake::mapped==Ids({2}) && image()==2);
    Fake::done.clear();
    // The slack check uses the time after audio. The boundary is inclusive.
    tick(50,[] { Fake::done={3}; },guard_ns-1);
    CHECK(outcome==Outcome::deadline && sent && image()==2 && Fake::mapped.empty());
    CHECK(video.driver->pending==2);
    Fake::done.clear();
    tick(67,silent,guard_ns);
    CHECK(first==Ids({5,4,3}) && Fake::mapped==Ids({4,3}));
    CHECK(outcome==Outcome::busy && sent && image()==2 && video.driver->pending==3);
    // Newest prior slot first. Success drops only what is older.
    tick(84,[] { Fake::done={3,4,6}; });
    CHECK(outcome==Outcome::success && Fake::mapped==Ids({5,4}) && image()==4);
    CHECK(video.driver->pending==2 && Fake::discarded==1);
    Fake::done.clear();
    tick(100,silent);
    tick(117,silent);
    CHECK(video.driver->pending==4);
    // With a full ring nothing is submitted, so all four slots are prior.
    tick(134,silent);
    CHECK(outcome==Outcome::busy && Fake::mapped==Ids({8,7,6,5}) && video.driver->pending==4);
    tick(150,[] { Fake::done={5,8}; });
    CHECK(outcome==Outcome::success && Fake::mapped==Ids({8}) && image()==8);
    CHECK(!video.driver->pending && Fake::discarded==4 && Fake::last_id==8);
    Fake::produce=false;
    tick(167,silent);
    CHECK(outcome==Outcome::no_prior && sent && image()==8 && first.empty() && Fake::mapped.empty());
    Fake::produce=true;
    Fake::done.clear();
    tick(184,silent);

    // An error discards every pixel and holds the app until the usual retry.
    tick(200,[] { Fake::error_id=9; });
    CHECK(outcome==Outcome::error && !sent && !video.driver && video.image.empty());
    CHECK(video.reason=="frame - Map failed (HRESULT 0x887A0005)");
    Fake::error_id=0;
    ns=1199*ms;
    CHECK(video.poll(live,select,ns,false)==Result::Blocked && !video.driver);
    CHECK(video.reason=="frame - Map failed (HRESULT 0x887A0005)");
    Fake::done={11};
    tick(1200,silent);
    CHECK(sent && image()==11 && first==Ids({11}) && video.reason.empty());

    // A source change during audio beats a successful retry.
    Fake::done.clear();
    tick(1217,silent);
    tick(1234,[&] { Fake::done={12}; focus=b; });
    CHECK(outcome==Outcome::success && !sent && !video.driver && video.image.empty());
    Fake::done={12,13,14};
    tick(1250,silent);
    CHECK(sent && first==Ids({14}) && image()==14 && video.opened==b);

    // Desktop capture never retries.
    Fake::done={15};
    auto desktop=[&] { return live.display_only(); };
    CHECK(video.poll(live,desktop,1267*ms,false)==Result::Picture && !video.opened);
    CHECK(video.poll(live,desktop,1284*ms,false)==Result::Picture);
    CHECK(video.poll(live,desktop,1300*ms,false)==Result::Picture);
    Fake::done={16};
    Fake::mapped.clear();
    CHECK(video.retry_readback(1400*ms,1300*ms,[] { return uint64_t{0}; })==Outcome::unavailable);
    CHECK(Fake::mapped.empty() && image()==15);

    // Nor does a source without an image to repeat.
    Fake::done.clear();
    ns=1317*ms;
    CHECK(video.poll(live,select,ns,false)==Result::Pending);
    ns=1334*ms;
    CHECK(video.poll(live,select,ns,false)==Result::Pending && video.driver->pending==2);
    Fake::done={18};
    Fake::mapped.clear();
    CHECK(video.retry_readback(1400*ms,ns,[] { return uint64_t{0}; })==Outcome::unavailable);
    CHECK(Fake::mapped.empty() && video.image.empty());
}

void recording() {
    using namespace fr::perf;
    auto make=[](Outcome outcome) {
        Bucket b{};
        b.retry.observe(true);
        b.retry.note(outcome);
        if (outcome==Outcome::fresh || outcome==Outcome::success) b.collected=1;
        else if (outcome!=Outcome::no_prior) b.gpu_wait_ticks=1;
        return b;
    };
    {
        Recorder r({1,3440,1440,60,true,false},0,sink);
        uint64_t n=0;
        for (auto o:{Outcome::fresh,Outcome::no_prior,Outcome::success,Outcome::busy,Outcome::deadline}) {
            auto b=make(o);
            if (o==Outcome::success) { b.retry.time.add(300); b.collected_id=b.sent_id=7; }
            if (o==Outcome::busy) b.retry.time.add(100);
            r.record(n+1,n,Mode::WGC,b,10);
            ++n;
        }
        auto failed=make(Outcome::error);
        failed.retry.time.add(50);
        r.record(n+1,n,Mode::Blocked,failed,0);
        r.record(n+2,n+1,Mode::Blocked,{},0);
    }
    CHECK(row_count==2);
    const auto& wgc=rows[0];
    const auto& s=wgc.data.retry;
    CHECK(wgc.ticks==5 && wgc.fresh==2 && wgc.repeats==3 && !wgc.missed);
    CHECK(wgc.data.collected==2 && wgc.data.collected_id==7 && wgc.data.sent_id==7);
    CHECK(s.prior_busy==s.success+s.busy+s.deadline+s.errors);
    CHECK(wgc.repeats==s.no_prior+s.busy+s.deadline);
    CHECK(wgc.repeat_pending==2 && wgc.repeat_idle==1);
    CHECK(tail(csv_row(wgc))==",1,1,3,1,1,1,0,2,200,300,2,0\n");
    CHECK(tail(csv_row(rows[1]))==",1,0,1,0,0,0,1,1,50,50,,0\n");

    // Blank means unknown. Zero is an observed count.
    Row row{};
    CHECK(tail(csv_row(row))==std::string(12,',')+"\n");
    row.data.retry.observe(false);
    CHECK(tail(csv_row(row))==",0"+std::string(11,',')+"\n");
    row.data.retry.observe(true);
    CHECK(tail(csv_row(row))==",1,0,0,0,0,0,0,0,,,,0\n");
    CHECK(tail(csv_header())==",readback_retry_enabled,readback_no_prior,readback_prior_busy"
        ",readback_retry_success,readback_retry_busy,readback_retry_deadline,readback_retry_error"
        ",readback_retry_n,readback_retry_mean_ns,readback_retry_max_ns"
        ",readback_retry_sent_ticks,readback_retry_sent_omitted\n");
    CHECK(csv_header().find(",tcp_video_worst_sender_ms,readback_retry_enabled,")!=std::string::npos);
}

// AC-074. Only retried frames that were actually sent are listed.
void sent_ticks() {
    using namespace fr::perf;
    auto list=[](const Row& row) {
        const auto line=csv_row(row), header=csv_header();
        CHECK(std::count(line.begin(),line.end(),',')==std::count(header.begin(),header.end(),','));
        const auto at=line.rfind(',',line.rfind(',')-1);
        return line.substr(at+1,line.size()-at-2);
    };
    Bucket hit{}, repeat{};
    hit.retry.observe(true);
    hit.retry.note(Outcome::success);
    hit.collected=1;
    repeat.retry.observe(true);
    repeat.retry.note(Outcome::busy);
    row_count=0;
    {
        Recorder r({1,3440,1440,60,true,false},0,sink);
        uint64_t n=0;
        auto record=[&](Mode mode,const Bucket& b,uint64_t bytes) { r.record(n+1,n,mode,b,bytes); ++n; };
        // Ticks 0 to 9 alternate a sent retry with a repeated frame.
        for (int i=0;i<5;++i) { record(Mode::WGC,hit,10); record(Mode::WGC,repeat,10); }
        // Collected, but the final source check failed or the tick was blocked.
        record(Mode::Waiting,hit,0);
        record(Mode::Blocked,hit,0);
        // Ticks 12 to 21. Two more than fit. The list restarts with the row.
        for (int i=0;i<10;++i) record(Mode::WGC,hit,10);
    }
    CHECK(row_count==4);
    CHECK(list(rows[0])=="0|2|4|6|8,0" && rows[0].data.retry.success==5);
    CHECK(list(rows[1])==",0" && rows[1].data.retry.success==1);
    CHECK(list(rows[2])==",0" && rows[2].data.retry.success==1);
    CHECK(list(rows[3])=="12|13|14|15|16|17|18|19,2" && rows[3].data.retry.success==10);

    // Exactly full omits nothing.
    RetrySent full{};
    CHECK(!full.used() && !full.omitted());
    for (uint64_t i=0;i<8;++i) full.add(i);
    CHECK(full.used()==8 && !full.omitted() && full.ticks[7]==7);
    full.add(8);
    CHECK(full.used()==8 && full.omitted()==1 && full.ticks[7]==7);
}
} // namespace

int main() {
    options();
    policy();
    capture();
    recording();
    sent_ticks();
    std::cout << "Readback retry checks passed\n";
}
