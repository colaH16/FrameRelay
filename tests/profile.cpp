#include "../windows/profile.hpp"
#include <array>
#include <iostream>
#include <string_view>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::cerr << "Failure at " << __LINE__ << '\n'; return 1; } } while(false)

using namespace fr::perf;
namespace {
std::array<Row,12> log_rows{};
size_t size_used=0;
void sink(const Row& r) noexcept { log_rows.at(size_used++)=r; }
}
int main() {
    // AC-030. Profiling pointers never escape the capture thread or a failed poll.
    CHECK(!active);
    Bucket fresh{}, repeat{};
    try {
        Bind bind(&fresh);
        CHECK(active==&fresh);
        bool isolated=false;
        std::thread other([&]{ isolated=active==nullptr; });
        other.join();
        CHECK(isolated);
        throw 1;
    } catch (int) {}
    CHECK(!active);
    fresh.acquired=fresh.submitted=fresh.collected=1;
    fresh.memcpy_time.add(1'250'000);
    fresh.gpu_pack.add(150'000);
    fresh.send.add(2'000'000);
    repeat.map_busy=1;
    repeat.send.add(4'000'000);
    repeat.gpu_invalid=1;
    const auto start=clock_ns()-3'000'000'000;
    {
        Recorder r({4,3440,1440,60,true,false},start,sink);
        r.record(start,0,Mode::Waiting,{},0);
        r.record(start+16'666'667,1,Mode::WGC,fresh,100);
        r.record(start+66'666'667,4,Mode::WGC,repeat,100);
        r.record(start+1'016'666'667,5,Mode::WGC,repeat,100);
        r.record(start+1'020'000'000,6,Mode::Blocked,{},0);
        r.record(start+1'040'000'000,7,Mode::DXGI,fresh,100);
    }
    CHECK(size_used==5 && log_rows[0].mode==Mode::Waiting);
    const auto& a=log_rows[1];
    CHECK(a.mode==Mode::WGC && a.index==2 && a.ticks==2 && a.missed==2);
    CHECK(a.end_ns-a.start_ns==1'000'000'000);
    CHECK(a.fresh==1 && a.repeats==1 && a.video_bytes==200);
    CHECK(a.repeat_idle==1 && !a.repeat_pending);
    CHECK(a.data.send.count==2 && a.data.send.total==6'000'000 && a.data.send.peak==4'000'000);
    CHECK(a.data.map_busy==1 && a.data.gpu_invalid==1);
    CHECK(log_rows[2].data.gpu_pack.count==0 && log_rows[2].repeats==1);
    CHECK(log_rows[3].mode==Mode::Blocked && log_rows[3].repeats==0);
    CHECK(log_rows[4].mode==Mode::DXGI && log_rows[4].fresh==1);
    {
        Recorder next({5,3840,2160,30,false,true},clock_ns(),sink);
        next.record(clock_ns(),0,Mode::DXGI,repeat,123);
    }
    CHECK(size_used==6 && log_rows[5].index==1 && !log_rows[5].missed);
    // AC-032/033. The consuming tick can land in another row. Never
    // coalesce two disjoint gaps into one range or count a repeat as a miss.
    {
        Recorder r({6,3440,1440,60,true,false},start,sink);
        Bucket b{};
        b.dequeued=2; b.superseded=1; b.early_hits=1;
        b.audio_read.add(500); b.audio_send.add(800);
        b.collected=1; b.sent_id=b.collected_id=7;
        r.record(start,0,Mode::WGC,b,100);
        Gap g{};
        g.first=1; g.last=2; g.late_ns=34'000'000;
        g.counts[static_cast<size_t>(Phase::audio_send)]=2;
        g.trace[g.used++]={Phase::audio_send,2};
        repeat.gpu_wait_ticks=1;
        r.record(start+1'000'000'000,3,Mode::WGC,repeat,100,g);
        r.record(start+1'050'000'000,6,Mode::WGC,repeat,100);
    }
    CHECK(size_used==9 && log_rows[6].data.sent_id==7);
    CHECK(log_rows[6].data.dequeued==2 && log_rows[6].data.superseded==1);
    CHECK(log_rows[6].data.audio_read.total==500 && log_rows[6].data.audio_send.total==800);
    CHECK(log_rows[7].gap.first==1 && log_rows[7].gap.last==2 && log_rows[7].repeats==1);
    CHECK(log_rows[7].gap.counts[static_cast<size_t>(Phase::audio_send)]==2);
    CHECK(log_rows[8].gap.counts[static_cast<size_t>(Phase::unknown)]==2);
    CHECK(csv_row(log_rows[7]).find(std::string(",1,2,34000000,1,0,4:2,0,0,0,0,2,0,0,0,0")+std::string(20,',')+"0,")!=std::string::npos);
    const auto header=csv_header();
    CHECK(header.find("gpu_readback_mean_ns")!=std::string::npos);
    CHECK(csv_row(a).find(",WGC,3440,1440,60,HDR_PQ,v210,2,2,1,1,200,")!=std::string::npos);
    CHECK(csv_row(a).find(",2,3000000,4000000,")!=std::string::npos);
    CHECK(csv_row(log_rows[5]).find(",DXGI,3840,2160,30,SDR,packed420,")!=std::string::npos);
    CHECK(csv_row(log_rows[2]).find(",0,,,0,,,0,,,")!=std::string::npos);
    for (size_t i=0;i<size_used;++i) {
        const auto data=csv_row(log_rows[i]);
        CHECK(std::count(data.begin(),data.end(),',')==std::count(header.begin(),header.end(),','));
        CHECK(data.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_:|,\n")==std::string::npos);
    }
    return 0;
}
