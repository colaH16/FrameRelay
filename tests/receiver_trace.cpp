// AC-044..046, AC-050, AC-053/054. Isolated from user logs and from the running OBS.
#include "../mac/receive_trace.hpp"
#include <array>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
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

struct ScriptedReceive {
    struct Call {
        size_t offset, requested;
        ssize_t result;
        uint64_t wall;
        int64_t cpu;
        int error = 0;
    };
    std::vector<Call> calls;
    std::array<uint8_t, 8> body{};
    size_t next = 0;
    uint64_t wall = 100'000'000;
    int64_t thread_cpu = 100;
    unsigned clocks = 0, cpu_queries = 0;
    std::vector<size_t> unread_at;
    std::string events;
    bool unavailable = false;
    Writer *stop_on_receive{};

    explicit ScriptedReceive(std::vector<Call> script) : calls(std::move(script)) {}

    uint64_t now() { ++clocks; events += 'N'; return wall; }
    int64_t cpu() { ++cpu_queries; events += 'C'; return unavailable ? -1 : thread_cpu; }
    int unread(int fd)
    {
        CHECK(fd == 7);
        events += 'U';
        unread_at.push_back(next);
        return unavailable ? -1 : static_cast<int>(next);
    }
    ssize_t receive(int fd, uint8_t *p, size_t bytes)
    {
        CHECK(fd == 7 && next < calls.size());
        events += 'R';
        const auto &call = calls[next++];
        CHECK(p == body.data() + call.offset && bytes == call.requested);
        wall += call.wall;
        thread_cpu += call.cpu;
        for (ssize_t i = 0; i < call.result; ++i)
            p[i] = static_cast<uint8_t>(call.offset + i + 1);
        if (stop_on_receive && next == 1) stop_on_receive->stop();
        errno = call.error;
        return call.result;
    }
    bool run(Read *part, ProbeGate gate = {})
    {
        const bool result = read_measured(7, body.data(), body.size(), part, *this, gate);
        CHECK(next == calls.size());
        return result;
    }
};

static void measured_receive_edges()
{
    using Call = ScriptedReceive::Call;
    constexpr uint64_t ms = 1'000'000;
    const std::vector<Call> steps{{0,8,2,2*ms,3}, {2,6,-1,3*ms,5,EINTR},
                                  {2,6,3,5*ms,7}, {5,3,3,5*ms,11}};

    // AC-053: tracing off performs recv, without even a wall clock query.
    ScriptedReceive disabled{steps};
    CHECK(disabled.run(nullptr) && !disabled.clocks && !disabled.cpu_queries && disabled.unread_at.empty());

    // AC-054: each possible winning attempt, including ties and an EINTR.
    for (const size_t winner : {1u, 2u, 3u, 4u}) {
        ScriptedReceive rx{steps};
        if (winner != 3) rx.calls[winner-1].wall = 6*ms;
        Read r{};
        r.video = r.detail = true;
        CHECK(rx.run(&r));
        const auto &expected = rx.calls[winner-1];
        CHECK(r.attempts == 4 && r.calls == 3 && r.partial == 2 && r.interrupts == 1);
        CHECK(r.first_end == rx.calls[0].wall + 100*ms);
        CHECK(r.longest_call == winner && r.longest == expected.wall &&
              r.longest_offset == expected.offset && r.longest_request == expected.requested &&
              r.longest_return == expected.result && r.longest_cpu == expected.cpu);
        // AC-063: exact existing samples, first tie retained, no extra clocks.
        uint64_t max_start = 100*ms;
        for (size_t i = 0; i + 1 < winner; ++i) max_start += rx.calls[i].wall;
        CHECK(r.longest_start == max_start && r.longest_end == max_start + expected.wall);
        CHECK(rx.clocks == 9);
        CHECK(r.longest_before == static_cast<int>(winner-1) &&
              r.longest_after == static_cast<int>(winner));
        CHECK(r.cpu == 26 && rx.cpu_queries == 10);
        std::vector<size_t> expected_probes;
        uint64_t longest = 0;
        for (size_t i = 0; i < rx.calls.size(); ++i) {
            expected_probes.push_back(i);
            if (rx.calls[i].wall > longest) {
                longest = rx.calls[i].wall;
                expected_probes.push_back(i+1);
            }
        }
        CHECK(rx.unread_at == expected_probes);
        CHECK((rx.body == std::array<uint8_t,8>{1,2,3,4,5,6,7,8}));
    }

    ScriptedReceive ordinary{steps};
    Read video{};
    video.video = true;
    CHECK(ordinary.run(&video));
    CHECK(video.cpu == 26 && ordinary.cpu_queries == 2 && video.longest_cpu == -1);
    CHECK(video.longest_before == -1 && video.longest_after == 3);
    CHECK((ordinary.unread_at == std::vector<size_t>{3}));

    ScriptedReceive short_calls{{{0,8,8,4*ms-1,0}}};
    Read short_video{};
    short_video.video = true;
    CHECK(short_calls.run(&short_video));
    CHECK(short_video.cpu == 0 && short_video.longest_after == -1 && short_calls.unread_at.empty());
    ScriptedReceive threshold{{{0,8,8,4*ms,0}}};
    Read at_threshold{};
    at_threshold.video = true;
    CHECK(threshold.run(&at_threshold) && at_threshold.longest_after == 1);

    ScriptedReceive nonvideo{steps};
    Read header{};
    header.detail = true; // A flag alone must not enable video probes.
    CHECK(nonvideo.run(&header) && header.cpu == -1 && header.longest_cpu == -1);
    CHECK(!nonvideo.cpu_queries && nonvideo.unread_at.empty());

    // Legacy first-call sample still works on audio and has independent fields.
    ScriptedReceive audio{steps};
    Read first{};
    first.sample_first = true;
    CHECK(audio.run(&first) && first.longest_call == 3 && first.longest_cpu == -1);
    CHECK(first.sample_wall == 2*ms && first.sample_cpu == 3 &&
          first.unread_before == 0 && first.unread_after == 1 && first.cpu == -1);
    CHECK(audio.cpu_queries == 2 && (audio.unread_at == std::vector<size_t>{0,1}));

    ScriptedReceive combined{steps};
    Read both{};
    both.video = both.detail = both.sample_first = true;
    CHECK(combined.run(&both) && both.sample_wall == 2*ms && both.sample_cpu == 3);
    CHECK(both.longest_call == 3 && both.longest_cpu == 7 && both.cpu == 26);
    CHECK(both.unread_before == 0 && both.unread_after == 1 &&
          both.longest_before == 2 && both.longest_after == 3);

    // EOF and hard errors contribute an attempt, but never a successful call.
    for (const ssize_t result : {0, -1}) {
        ScriptedReceive rx{{{0,8,2,ms,0}, {2,6,result,5*ms,0,EIO}}};
        Read failed{};
        failed.video = failed.detail = true;
        CHECK(!rx.run(&failed));
        CHECK(failed.attempts == 2 && failed.calls == 1 && failed.partial == 1 && !failed.interrupts);
        CHECK(failed.longest_call == 2 && failed.longest_offset == 2 &&
              failed.longest_request == 6 && failed.longest_return == result);
    }

    // A measured zero is serialized; unavailable CPU and queue probes are blank.
    Row row{};
    row.body.video = row.body.detail = true;
    ScriptedReceive zero{{{0,8,8,ms,0}}};
    CHECK(zero.run(&row.body));
    // Unread and CPU probes bracket the wall clocks around recv.
    CHECK(zero.events.find("UCNRNCU") != std::string::npos);
    const auto valid = fields(line(row, 0));
    CHECK(valid.at("body_detail") == "1" && valid.at("body_cpu_ns") == "0" &&
          valid.at("body_max_cpu_ns") == "0" && valid.at("body_max_unread_before_bytes") == "0" &&
          valid.at("body_max_unread_after_bytes") == "1");
    row.body = {};
    row.body.video = row.body.detail = true;
    ScriptedReceive missing{{{0,8,8,ms,0}}};
    missing.unavailable = true;
    CHECK(missing.run(&row.body));
    const auto unknown = fields(line(row, 0));
    CHECK(unknown.at("body_detail") == "1" && unknown.at("body_cpu_ns").empty() &&
          unknown.at("body_max_cpu_ns").empty() && unknown.at("body_max_unread_before_bytes").empty() &&
          unknown.at("body_max_unread_after_bytes").empty());
    row.body = video;
    const auto plain = fields(line(row, 0));
    CHECK(plain.at("body_detail") == "0");
    CHECK(plain.at("body_max_start_ns") == "105000000" && plain.at("body_max_end_ns") == "110000000");
    const auto empty = fields(line(Row{}, 0));
    CHECK(empty.at("body_detail").empty());
    for (const auto *name : {"trace_session", "receiver_pid", "receiver_tid",
                             "body_max_start_ns", "body_max_end_ns"})
        CHECK(empty.at(name).empty());
    row.body = first; // Audio has a maximum, but no video interval.
    CHECK(fields(line(row, 0)).at("body_max_start_ns").empty());
}

// AC-061: parallel writers, reconnects and restarts remain distinguishable.
static void trace_identity(const fs::path &dir)
{
    const fr::Header h{fr::signature,fr::Audio,8,0,0,1,1,0,0,fr::profile(true,2)};
    const auto packet = [&](Cursor &cursor) {
        auto *r = cursor.begin();
        CHECK(r);
        r->body.end = now();
        cursor.complete(h, -1);
    };
    const auto check_ids = [](const auto &row, uint64_t tid) {
        CHECK(row.at("receiver_pid") == std::to_string(getpid()));
        CHECK(row.at("receiver_tid") == (tid ? std::to_string(tid) : ""));
        const auto session = std::stoull(row.at("trace_session"));
        CHECK(session > 0 && session <= uint64_t(INT64_MAX));
        return session;
    };
    Writer a, b;
    CHECK(a.start(10s) && b.start(10s));
    uint64_t network = 0;
    std::thread first([&] {
        network = thread_id();
        { Cursor cursor(a); packet(cursor); packet(cursor); }
        { Cursor cursor(a); packet(cursor); } // Reconnect in the same session.
    });
    first.join();
#ifdef __APPLE__
    CHECK(network && network != thread_id());
#endif
    a.stop(); done(a);
    // The other writer's file is still open; find the completed one by its footer.
    uint64_t session = 0;
    const auto take = [&] {
        for (const auto &entry : fs::directory_iterator(dir)) {
            std::ifstream input(entry.path());
            std::vector<std::string> rows;
            for (std::string s; std::getline(input, s);) rows.push_back(s);
            if (rows.empty() || !rows.back().starts_with("#end\t")) continue;
            input.close();
            CHECK(fs::remove(entry.path()));
            return rows;
        }
        CHECK(false);
        return std::vector<std::string>{};
    };
    auto rows = take();
    CHECK(rows.size() == 5);
    const std::array<std::pair<const char *, const char *>, 3> expected{{{"1","1"}, {"1","2"}, {"2","1"}}};
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto row = fields(rows[i+1]);
        CHECK(row.at("stream") == expected[i].first && row.at("ordinal") == expected[i].second);
        const auto id = check_ids(row, network);
        CHECK(!session || id == session);
        session = id;
    }
    { Cursor cursor(b); packet(cursor); }
    b.stop(); done(b);
    rows = take();
    CHECK(rows.size() == 3);
    const auto parallel = check_ids(fields(rows[1]), thread_id());
    CHECK(a.start(10s));
    { Cursor cursor(a); packet(cursor); }
    a.stop(); done(a);
    rows = take();
    CHECK(rows.size() == 3);
    const auto restarted = fields(rows[1]);
    const auto next = check_ids(restarted, thread_id());
    CHECK(restarted.at("stream") == "1");
    CHECK(session != parallel && session != next && parallel != next);
}

int main()
{
    measured_receive_edges();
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
    trace_identity(dir);

    // AC-053. Stop inside a partial receive. No further probes, even when
    // the remainder spans multiple calls, and no loss of payload bytes.
    CHECK(w.start());
    const ProbeGate saved{&w, w.active()};
    Read stopped{};
    stopped.video = stopped.detail = true;
    ScriptedReceive mid{{{0,8,2,5,2}, {2,6,3,4,2}, {5,3,3,3,1}}};
    mid.stop_on_receive = &w;
    CHECK(mid.run(&stopped, saved) && !saved.open());
    CHECK(mid.cpu_queries == 2 && mid.unread_at == std::vector<size_t>{0});
    CHECK((mid.body == std::array<uint8_t,8>{1,2,3,4,5,6,7,8}));
    done(w);
    CHECK(lines(dir).size() == 2);
    // A header from a previous session must not acquire the new session.
    CHECK(w.start());
    ScriptedReceive late{{{0,8,8,1,1}}};
    CHECK(late.run(&stopped, saved) && !late.clocks && !late.cpu_queries && late.unread_at.empty());
    CHECK(w.active());
    w.stop(); done(w);
    CHECK(lines(dir).size() == 2);
    CHECK(w.start(10ms));
    const ProbeGate expiring{&w, w.active()};
    done(w);
    ScriptedReceive expired{{{0,8,8,1,1}}};
    CHECK(expired.run(&stopped, expiring) && !expired.clocks && !expired.cpu_queries && expired.unread_at.empty());
    CHECK(lines(dir).size() == 2);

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
    split.large = true;
    split.queued_video = 2; split.queued_audio = 960; split.queued_bytes = 4096;
    split.high_video = 18; split.high_audio = 16800; split.high_bytes = 8192;
    split.saturated = 3; split.saturated_ns = 700; split.drains = 4; split.drain_ns = 900;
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
    // Pushed by the delivery thread, but identified by the receiving thread.
    CHECK(b.at("receiver_tid") == (thread_id() ? std::to_string(thread_id()) : ""));
    CHECK(b.at("split") == "1" && b.at("delivered") == "1" && b.at("queue_depth") == "1");
    CHECK(b.at("queue_wait_ns") == "500" && b.at("backpressure_ns") == "300");
    CHECK(b.at("read_gap_ns") == "1000" && b.at("obs_ns") == "2000" && b.at("post_obs_ns").empty());
    CHECK(!b.at("body_max_call").empty() && !b.at("body_max_offset_bytes").empty());
    // New columns are appended after every column of the previous build.
    const auto schema = columns();
    CHECK(schema.find("\tqos_state\tlarge_buffers\tqueued_video\t") != std::string::npos);
    CHECK(schema.ends_with("\tdrain_waits\tdrain_wait_ns\n"));
    const std::array<std::pair<const char *, const char *>, 11> buffers{{
        {"large_buffers","1"}, {"queued_video","2"}, {"queued_audio_frames","960"}, {"queued_bytes","4096"},
        {"high_video","18"}, {"high_audio_frames","16800"}, {"high_bytes","8192"},
        {"saturated_packets","3"}, {"saturated_wait_ns","700"}, {"drain_waits","4"}, {"drain_wait_ns","900"}}};
    for (const auto &[name, value] : buffers) CHECK(b.at(name) == value);
    CHECK(a.at("large_buffers") == "0" && a.at("queued_video").empty() && a.at("drain_wait_ns").empty());
    split.delivered = split.queue_wait = split.queue_depth = 0;
    const auto cancelled = fields(line(split, 0));
    CHECK(cancelled.at("large_buffers") == "1" && cancelled.at("high_bytes").empty());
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
