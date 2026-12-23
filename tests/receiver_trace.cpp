// AC-044..046, AC-050. Isolated from user logs and from the running OBS.
#include "../mac/receive_trace.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <vector>

using namespace std::chrono_literals;
using namespace fr::rx;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; std::abort(); } } while (0)

static void done(Writer &w)
{
    for (int i=0; i<2000 && w.busy(); ++i) std::this_thread::sleep_for(1ms);
    CHECK(!w.busy() && !w.active());
}

static auto fields(const std::string &serialized)
{
    std::map<std::string, std::string> fields;
    std::istringstream header(columns()), row(serialized);
    for (std::string name, value; std::getline(header, name, '\t');) {
        value.clear();
        std::getline(row, value, '\t');
        if (name.ends_with('\n')) name.pop_back();
        if (value.ends_with('\n')) value.pop_back();
        fields.emplace(name, value);
    }
    return fields;
}

static std::vector<std::string> lines(const fs::path &dir)
{
    const auto first = fs::directory_iterator(dir);
    CHECK(first != fs::directory_iterator{});
    const auto file = first->path();
    CHECK(fs::is_regular_file(file));
    std::ifstream input(file);
    std::vector<std::string> rows;
    for (std::string s; std::getline(input,s);) rows.push_back(s);
    CHECK(rows.size() >= 2 && rows.front()+"\n" == columns());
    CHECK(fs::remove(file));
    return rows;
}

int main()
{
    char pattern[] = "/tmp/fr-rx-test.XXXXXXXX";
    CHECK(mkdtemp(pattern));
    CHECK(!setenv("HOME",pattern,1));
    auto logs = fs::path(pattern)/"Library/Logs";
    auto dir = logs/"FrameRelay";
    fs::create_directories(logs);
    // No consumer thread. The deadline still closes the gate, even if
    // opening or writing the file would be blocked past the time limit.
    Window window;
    window.open(1,300);
    CHECK(window.check(1,299)==1 && !window.check(1,300) && !window.active());
    window.open(2,700);
    CHECK(!window.check(1,701) && window.check(2,699)==2);
    Writer w;
    CHECK(!w.start(301s));
    Cursor cursor(w);
    CHECK(!cursor.begin() && !w.active() && !fs::exists(dir));

    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd)==0);
    auto h = fr::Header{fr::signature,fr::Audio,8,0,0,1,9007199254740993ULL,0,0,fr::profile(true,2)};
    CHECK(w.start(10s) && !w.start());
    const auto old = w.active();
    auto *r = cursor.begin();
    CHECK(r && old);
    CHECK(write(fd[0],"a",1)==1);
    std::thread send_body([&] {
        std::this_thread::sleep_for(50ms);
        CHECK(write(fd[0],"bcdefgh",7)==7);
    });
    char payload[8];
    CHECK(read_all(fd[1],payload,8,&r->body));
    send_body.join();
    CHECK(r->body.partial && r->body.calls>=2 && r->body.inside>=10'000'000);
    CHECK(r->body.sample_first && r->body.sample_cpu >= 0 && r->body.unread_before == 1 &&
          r->body.unread_after == 0);
    cursor.complete(h,fd[1]);
    CHECK(r->unread==0 && r->rcvbuf>0);
    const auto end = r->body.end;
    std::mutex mu;
    { MeasuredLock lock(mu,r); std::this_thread::sleep_for(2ms); }
    CHECK(r->lock_hold>=1'000'000 && r->media_end==56);
    r->obs_begin=now();
    std::this_thread::sleep_for(2ms);
    r->obs_end=now();
    auto observed=*r;
    r->delivered = 1;
    observed.next=now();
    CHECK(observed.next-end>=3'000'000);
    r=cursor.begin();
    CHECK(!r->body.sample_first);
    r->body.end=now();
    cursor.complete(h,fd[1]);
    CHECK(r->ordinal==2 && r->media_end==112 && r->rcvbuf==-1 && r->unread==-1);
    cursor.boundary();
    r=cursor.begin();
    r->body.end=now();
    cursor.complete(h,fd[1]);
    CHECK(r->stream==2 && r->ordinal==1);
    cursor.boundary();
    w.stop(); done(w);
    CHECK(!w.failed() && w.written()==3 && !w.lost());
    auto result=lines(dir);
    CHECK(result.size()==5 && result[1].starts_with("1\t1\t56\t2\t0\t9007199254740993\t8\t"));
    CHECK(result[3].starts_with("2\t1\t56\t") && result.back()=="#end\t0");
    const auto a = fields(result[1]);
    CHECK(a.at("split") == "0" && a.at("delivered") == "1" && a.at("queue_wait_ns").empty());
    CHECK(a.at("body_sample_call") == "1" && !a.at("body_sample_cpu_ns").empty());
    CHECK(fields(result[2]).at("body_sample_cpu_ns").empty());
    close(fd[0]);
    CHECK(!read_all(fd[1],payload,1));
    close(fd[1]);

    CHECK(w.start(35ms));
    w.push(old,observed); // Late completion from the previous recording.
    done(w);
    CHECK(!w.failed() && !w.written() && lines(dir).size()==2);

    CHECK(w.start(10s));
    r = cursor.begin();
    r->body = observed.body;
    cursor.complete(h, -1);
    auto split = *r;
    split.split = true;
    split.delivered = 1;
    split.queue_depth = 1;
    split.queue_wait = 500;
    split.backpressure = 300;
    split.next = split.body.end + 1'000;
    split.obs_begin = split.next;
    split.obs_end = split.obs_begin + 2'000;
    const auto token = cursor.token();
    cursor.detach();
    cursor.boundary();
    std::thread delivery([&] { w.push(token, split); });
    delivery.join();
    w.stop(); done(w);
    CHECK(w.written() == 1);
    const auto b = fields(lines(dir)[1]);
    CHECK(b.at("split") == "1" && b.at("delivered") == "1" && b.at("queue_depth") == "1");
    CHECK(b.at("queue_wait_ns") == "500" && b.at("backpressure_ns") == "300");
    CHECK(b.at("read_gap_ns") == "1000" && b.at("obs_ns") == "2000" && b.at("post_obs_ns").empty());
    CHECK(!b.at("body_max_call").empty() && !b.at("body_max_offset_bytes").empty());
    split.delivered = split.queue_wait = split.queue_depth = 0;
    const auto cancelled = fields(line(split, 0));
    CHECK(cancelled.at("delivered") == "0" && cancelled.at("queue_wait_ns").empty());

    CHECK(w.start(20s));
    const auto current=w.active();
    for (int i=0; i<200000; ++i) w.push(current,observed);
    w.stop(); done(w);
    CHECK(!w.failed() && w.lost()>0 && w.lost()+w.written()==200000);
    result=lines(dir);
    CHECK(result.size()==w.written()+2 && result.back().starts_with("#end\t"));
    uint64_t lost=0;
    for (size_t i=1; i+1<result.size(); ++i)
        lost+=std::stoull(fields(result[i]).at("lost_before"));
    lost+=std::stoull(result.back().substr(result.back().rfind('\t')+1));
    CHECK(lost==w.lost());

    // Stop in the middle of a burst, then start again with the producer alive.
    std::atomic<bool> finish{};
    std::thread producer([&] {
        while (!finish) {
            if (auto id=w.active()) w.push(id,observed);
            std::this_thread::yield();
        }
    });
    for(int i=0; i<10; ++i) {
        CHECK(w.start());
        std::this_thread::sleep_for(2ms);
        w.stop(); done(w);
        CHECK(!w.failed() && lines(dir).size()==w.written()+2);
    }
    finish=true; producer.join();

    { Writer closing; CHECK(closing.start()); closing.push(closing.active(), observed); }
    CHECK(lines(dir).size()==3);
    CHECK(fs::remove(dir));
    fs::create_directory_symlink(logs,dir);
    CHECK(w.start()); done(w);
    CHECK(w.failed() && fs::is_symlink(dir));
    CHECK(fs::remove(dir) && fs::is_empty(logs));
    CHECK(w.start()); w.stop(); done(w);
    CHECK(!w.failed() && lines(dir).back()=="#end\t0");
    fs::remove_all(pattern);
}
