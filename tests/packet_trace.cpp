// AC-042. Portable tests without a socket, capture device or filesystem.
#include "../windows/packet_trace.hpp"
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::cerr << "failure at " << __LINE__ << '\n'; std::abort(); } } while(false)
using namespace fr::perf;

std::vector<std::string> fields(const std::string& line) {
    std::vector<std::string> result;
    size_t first=0;
    for (size_t i=0;i<line.size();++i) {
        if (line[i]!='\t' && line[i]!='\n') continue;
        result.push_back(line.substr(first,i-first));
        first=i+1;
    }
    return result;
}

int main() {
    const fr::Header video{fr::signature,fr::Video,13224960,3440,1440,1,9007199254740993ULL,37,60,258};
    const fr::Header audio{fr::signature,fr::Audio,3840,0,0,480,1234,0,0,258};
    MediaCursor stream{7};
    stream.sendBuffer=65536;
    WritePart h{},b{};
    h.wrote(48,48); h.ns=100;
    b.wrote(100,3840); b.wrote(3740,3740); b.ns=200;
    const Snapshot before{1,10,100,1,10,30,5,40,1000,42};
    const Snapshot after{1,25,105,1,13,30,6,41,900,0};
    auto first=stream.complete(video,990,h,{},before,after);
    auto second=stream.complete(audio,1020,h,b,before,after);
    CHECK(first.mediaEnd==13225008 && first.ordinal==1 && second.ordinal==2);
    CHECK(second.mediaEnd==13228896 && second.sequence==0);
    CHECK(fields(packet_line(first)).at(5)=="9007199254740993");
    const auto names=fields(packet_header());
    CHECK(names.size()==31 && names[25]=="sndbuf_bytes" && names[26]=="lost_before");
    CHECK(names[27]=="sndbuf_requested_bytes" && names[28]=="sndbuf_effective_bytes" &&
          names[29]=="sndbuf_state" && names[30]=="video_repeat");
    CHECK(packet_line(second)=="7\t2\t13228896\t2\t0\t1234\t3840\t1020\t100\t200\t1\t2\t0\t1"
          "\t1\t5\t0\t3\t0\t1\t1000\t900\t42\t0\t25\t65536\t0\t0\t\t0\t\n");
    MediaCursor trial{9};
    trial.requestedBuffer=trial.effectiveBuffer=134217728;
    trial.bufferState=1;
    auto row=fields(packet_line(trial.complete(video,1,h,b,before,after,0)));
    CHECK(row[27]=="134217728" && row[28]=="134217728" && row[29]=="1" && row[30]=="0");
    trial.effectiveBuffer=-1;
    trial.bufferState=2;
    row=fields(packet_line(trial.complete(video,1,h,b,before,after,1)));
    CHECK(row[27]=="134217728" && row[28].empty() && row[29]=="2" && row[30]=="1");
    auto third=MediaCursor{8}.complete(audio,2,h,b,{},{});
    auto f=fields(packet_line(third));
    CHECK(third.ordinal==1 && third.mediaEnd==3888 && third.stream==8);
    CHECK(f.size()==31);
    for (size_t i=14;i<=25;++i) CHECK(f[i].empty());
    third.before=before; third.after=after;
    third.before.version=third.after.version=0;
    f=fields(packet_line(third));
    CHECK(f[14]=="0" && f[15]=="5" && f[17].empty() && f[19].empty() && f[20]=="1000");
    third.after.version=1;
    CHECK(fields(packet_line(third))[14].empty());
    third.before.version=1;
    third.after.rwin=0;
    CHECK(fields(packet_line(third))[14].empty());

    PacketQueue<2> q;
    CHECK(q.push(first) && q.push(second) && !q.push(third));
    std::string out;
    bool refill=true;
    CHECK(q.drain([&](const std::string& text) {
        out+=text;
        if (refill) {
            refill=false;
            CHECK(q.push(third) && q.push(first) && !q.push(second));
            q.finish();
        }
        return true;
    }));
    third.lostBefore=1;
    CHECK(out==packet_line(first)+packet_line(second)+packet_line(third)+packet_line(first)+"#end\t1\n");
    PacketQueue<1> failed;
    CHECK(failed.push(first));
    failed.finish();
    CHECK(!failed.drain([](const std::string&) {return false;}));
    PacketQueue<1> empty;
    empty.finish();
    CHECK(empty.drain([](const std::string& s) {return s=="#end\t0\n";}));

    // AC-042. Stop an idle worker, then simulate a blocked disk on every
    // batch. Reuse the same slot and account for the last loss at shutdown.
    PacketQueue<1> idle;
    std::thread waiting([&] {
        CHECK(idle.drain([](const std::string& s) {return s=="#end\t0\n";}));
    });
    idle.finish();
    waiting.join();

    PacketQueue<1> live;
    std::atomic<unsigned> batches{0}, resume{0};
    std::string written,expected;
    std::thread consumer([&] {
        CHECK(live.drain([&](const std::string& line) {
            written+=line;
            if (line[0]!='#') {
                const auto n=++batches;
                batches.notify_one();
                resume.wait(n-1);
            }
            return true;
        }));
    });
    CHECK(live.push(first));
    expected=packet_line(first);
    for (unsigned i=1;i<=32;++i) {
        batches.wait(i-1);
        if (i<32) {
            second.ordinal=i+1;
            CHECK(live.push(second));
            CHECK(!live.push(first));
            second.lostBefore=i==1 ? 0 : 1;
            expected+=packet_line(second);
        }
        resume.store(i);
        resume.notify_one();
    }
    live.finish();
    consumer.join();
    CHECK(written==expected+"#end\t1\n");
}
