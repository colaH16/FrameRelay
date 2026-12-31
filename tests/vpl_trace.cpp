// AC-167: format, order, statuses and loss of the oneVPL stage trace, with a mock
// output. Needs no GPU, runtime or Windows. WriteFile, the performance counter
// and the place of each mark in the query need the Windows build.
#include "../windows/vpl_trace.hpp"

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>

#ifndef _WIN32
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

// Unlike assert, this stays active when NDEBUG is defined.
#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,      \
                         #condition);                                                 \
            std::exit(1);                                                             \
        }                                                                             \
    } while (false)

using namespace fr41::vpl;

namespace {

// Stands for the pipe: what is in here has left the process.
struct Sink {
    std::string text;
    int room = INT_MAX; // Writes that succeed.
    int opens = 0, writes = 0;
    bool present = true;
    std::int64_t now = 100;
};

struct Mock {
    Sink* sink = nullptr;
    bool open() noexcept { ++sink->opens; return sink->present; }
    bool write(const char* text, std::size_t size) noexcept
    {
        ++sink->writes;
        if (sink->room <= 0) return false;
        --sink->room;
        sink->text.append(text, size);
        return true;
    }
    std::int64_t ticks() noexcept { return sink->now++; }
};

Trace<Mock>* current = nullptr;
void mark(unsigned stage, int status) noexcept { current->mark(stage, status); }

struct Fixture {
    Sink sink;
    Trace<Mock> trace{Mock{&sink}};
    Fixture() { current = &trace; }
    ~Fixture() { current = nullptr; }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
};

// AC-167: numbers only, one whole line per mark, extremes fit.
void lines()
{
    const auto text = [](const Line& line) { return std::string(line.text, line.size); };
    CHECK(text(format_mark(1, 10, 0, 5)) == "1\t10\t0\t5\n");
    CHECK(text(format_mark(7, 51, -3, 123456789012)) == "7\t51\t-3\t123456789012\n");
    const auto longest = text(format_mark(UINT32_MAX, UINT_MAX, INT_MIN, INT64_MIN));
    CHECK(longest == "4294967295\t4294967295\t-2147483648\t-9223372036854775808\n");
    CHECK(longest.size() == 55);
    CHECK(longest.find_first_not_of("0123456789-\t\n") == std::string::npos);
}

// AC-167: every begin and return can be told apart, away from the caller's 1..9.
void numbers()
{
    const unsigned begins[]{
        stage::query, stage::adapter, stage::folder, stage::file, stage::load, stage::module_path,
        stage::functions, stage::general.enumerate, stage::general.release, stage::general.rest,
        stage::extended.enumerate, stage::extended.release, stage::extended.rest, stage::read,
        stage::initialize, stage::version, stage::set_handle, stage::get_handle,
        stage::implementation, stage::platform, stage::query_color, stage::query_plain,
        stage::release_device, stage::close, stage::removed, stage::unload, stage::kept};
    unsigned previous = 8;
    for (const auto begin : begins) {
        CHECK(begin % 2 == 0 && begin == previous + 2);
        previous = begin;
    }
    CHECK(previous + 1 < stage::unfinished);
}

// AC-167: the begin mark is out before the call runs, the status is the real one.
void order_and_status()
{
    Fixture f;
    mark(1, 0); // The caller shares the sequence.
    {
        Step outer(mark, stage::query);
        {
            Step step(mark, stage::load);
            CHECK(f.sink.text == "1\t1\t0\t100\n2\t10\t0\t101\n3\t18\t0\t102\n");
            step.done(126);
            step.done(0); // The first result stays.
        }
        Step step(mark, stage::removed);
        step.done(static_cast<int>(0x80004005u)); // E_FAIL
        outer.done(-1);
    }
    CHECK(f.sink.text == "1\t1\t0\t100\n2\t10\t0\t101\n3\t18\t0\t102\n4\t19\t126\t103\n"
                         "5\t58\t0\t104\n6\t59\t-2147467259\t105\n7\t11\t-1\t106\n");
    CHECK(f.trace.valid());

    CHECK(fail_code(0) == -1);
    CHECK(fail_code(126) == 126);
    CHECK(fail_code(INT_MIN) == INT_MIN);
}

// AC-167: leaving by an exception or without a result is never a normal return.
void unfinished()
{
    Fixture f;
    bool caught = false;
    try {
        Step outer(mark, stage::query);
        Step inner(mark, stage::initialize);
        throw std::runtime_error("mock");
    } catch (const std::runtime_error&) {
        caught = true;
    }
    CHECK(caught);
    CHECK(f.sink.text == "1\t10\t0\t100\n2\t38\t0\t101\n3\t99\t38\t102\n4\t99\t10\t103\n");
    { Step step(mark, stage::close); }
    CHECK(f.sink.text.ends_with("5\t56\t0\t104\n6\t99\t56\t105\n"));
}

// AC-167: a missing or broken output is noticed and leaves no gap in the lines.
void lost_output()
{
    {
        Fixture f;
        f.sink.present = false;
        CHECK(!f.trace.valid());
        mark(1, 0);
        CHECK(!f.trace.valid());
        CHECK(f.sink.opens == 1 && f.sink.writes == 0 && f.sink.text.empty());
    }
    {
        Fixture f;
        CHECK(f.trace.valid()); // May be asked before the first mark.
        f.sink.room = 2;
        for (unsigned i = 1; i <= 2; ++i) mark(i, 0);
        CHECK(f.trace.valid());
        mark(3, 0);
        CHECK(!f.trace.valid());
        f.sink.room = INT_MAX; // Coming back does not hide the loss.
        mark(4, 0);
        CHECK(!f.trace.valid());
        CHECK(f.sink.opens == 1 && f.sink.writes == 3);
        CHECK(f.sink.text == "1\t1\t0\t100\n2\t2\t0\t101\n");
    }
}

#ifndef _WIN32
struct Pipe {
    int end = -1;
    bool open() noexcept { return end >= 0; }
    bool write(const char* text, std::size_t size) noexcept
    {
        return ::write(end, text, size) == static_cast<ssize_t>(size);
    }
    std::int64_t ticks() noexcept { return 0; }
};
Trace<Pipe>* piped = nullptr;

// AC-167: the last mark survives a process that dies inside the call.
void killed_process()
{
    int ends[2]{};
    CHECK(pipe(ends) == 0);
    const auto child = fork();
    CHECK(child >= 0);
    if (!child) {
        Trace<Pipe> trace{Pipe{ends[1]}};
        piped = &trace;
        const Step::Mark write_mark = [](unsigned stage, int status) noexcept { piped->mark(stage, status); };
        Step outer(write_mark, stage::query);
        Step load(write_mark, stage::load);
        load.done(0);
        Step query(write_mark, stage::query_color);
        std::raise(SIGKILL);
        _exit(1);
    }
    close(ends[1]);
    std::string text;
    char buffer[256];
    for (ssize_t n = 0; (n = read(ends[0], buffer, sizeof(buffer))) > 0;)
        text.append(buffer, static_cast<std::size_t>(n));
    close(ends[0]);
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(text == "1\t10\t0\t0\n2\t18\t0\t0\n3\t19\t0\t0\n4\t50\t0\t0\n");
}
#endif

} // namespace

int main()
{
    lines();
    numbers();
    order_and_status();
    unfinished();
    lost_output();
#ifndef _WIN32
    killed_process();
#endif
}
