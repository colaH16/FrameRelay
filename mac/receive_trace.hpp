#pragma once
#include "trace_writer.hpp"
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <algorithm>
#include <cerrno>
#include <mutex>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread.h>
#endif

namespace fr::rx {

// Zero when unavailable.
inline uint64_t thread_id() noexcept
{
#ifdef __APPLE__
    uint64_t id = 0;
    return pthread_threadid_np(nullptr, &id) == 0 ? id : 0;
#else
    return 0;
#endif
}

inline int64_t thread_cpu_time() noexcept
{
    timespec time{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0) return -1;
    return int64_t(time.tv_sec) * 1'000'000'000 + time.tv_nsec;
}

inline int unread_bytes(int fd) noexcept
{
    int unread = 0;
    return ioctl(fd, FIONREAD, &unread) == 0 ? unread : -1;
}

// A blocking read or a wait for a free slot can outlive a diagnostic session.
struct ProbeGate {
    Writer *writer{};
    uint64_t token{};
    bool open() const noexcept { return !writer || (token && writer->active() == token); }
};

// The same recv loop is used with tracing off. Time inside recv includes
// copying and scheduling as well as waiting for bytes.
template<class Ops>
inline bool read_measured(int fd, void *buffer, size_t bytes, Read *part, Ops &ops,
                          ProbeGate gate = {}) noexcept
{
    auto *p = static_cast<uint8_t *>(buffer);
    const auto total = bytes;
    if (part && !gate.open()) part = nullptr;
    const bool video = part && part->video;
    if (part && !part->start) part->start = ops.now();
    const auto cpu_start = video ? ops.cpu() : -1;
    while (bytes) {
        if (part && !gate.open()) part = nullptr;
        const bool detail = part && video && part->detail;
        const bool sample = part && part->sample_first && !part->attempts;
        const auto before = (detail || sample) ? ops.unread(fd) : -1;
        const auto cpu_before = (detail || sample) ? ops.cpu() : -1;
        const auto begin = part ? ops.now() : 0;
        const auto n = ops.receive(fd, p, bytes);
        const bool interrupted = n < 0 && errno == EINTR;
        const auto end = part ? ops.now() : 0;
        if (part && !gate.open()) part = nullptr;
        if (part) {
            part->end = end;
            const auto cpu_after = (detail || sample) ? ops.cpu() : -1;
            const auto ns = part->end - begin;
            const bool longest = !part->longest_call || ns > part->longest;
            // Only a new maximum can still be the retained call at body end.
            const bool probe = longest && video && (detail || ns >= 4'000'000);
            const auto after = (sample || probe) ? ops.unread(fd) : -1;
            const auto cpu = cpu_before >= 0 && cpu_after >= cpu_before ? cpu_after - cpu_before : -1;
            part->inside += ns;
            ++part->attempts;
            if (longest) {
                part->longest = ns;
                part->longest_start = begin;
                part->longest_end = end;
                part->longest_call = part->attempts;
                part->longest_offset = total - bytes;
                part->longest_request = bytes;
                part->longest_return = n;
                part->longest_cpu = detail ? cpu : -1;
                part->longest_before = detail ? before : -1;
                part->longest_after = probe ? after : -1;
            }
            if (sample) {
                part->sample_wall = ns;
                part->sample_cpu = cpu;
                part->unread_before = before;
                part->unread_after = after;
            }
            if (interrupted) ++part->interrupts;
            if (n > 0) {
                if (!part->calls++) part->first_end = part->end;
                if (size_t(n) < bytes) ++part->partial;
            }
        }
        if (interrupted) continue;
        if (n <= 0) return false;
        bytes -= n;
        p += n;
    }
    if (part && video) {
        const auto cpu_end = ops.cpu();
        if (cpu_start >= 0 && cpu_end >= cpu_start) part->cpu = cpu_end - cpu_start;
    }
    return true;
}

inline bool read_all(int fd, void *buffer, size_t bytes, Read *part = nullptr,
                     ProbeGate gate = {}) noexcept
{
    struct SocketOps {
        uint64_t now() const { return fr::rx::now(); }
        int64_t cpu() const { return thread_cpu_time(); }
        int unread(int socket) const { return unread_bytes(socket); }
        ssize_t receive(int socket, uint8_t *p, size_t n) const { return recv(socket, p, n, 0); }
    } ops;
    return read_measured(fd, buffer, bytes, part, ops, gate);
}

class MeasuredLock {
    Row *row;
    uint64_t acquired;
    std::lock_guard<std::mutex> guard;
public:
    MeasuredLock(std::mutex &m, Row *r) : row(r), acquired(r ? now() : 0), guard(m)
    {
        if (row) {
            const auto start = acquired;
            acquired = now();
            row->lock_wait += acquired - start;
        }
    }
    ~MeasuredLock() { if (row) row->lock_hold += now() - acquired; }
};

// Only the network worker touches this cursor. A local stream need not
// have the same number as the sender's capture loop.
class Cursor {
    Writer &writer;
    uint64_t id{}, stream{}, ordinal{}, total{}, sample_at{}, recv_sample_at{};
    uint64_t pid{}, tid{};
    Row row{};
    bool pending{};
    void publish(uint64_t next) noexcept
    {
        if (pending) {
            row.next = next;
            writer.push(id, row);
            pending = false;
        }
    }
public:
    explicit Cursor(Writer &w) : writer(w) {}
    ~Cursor() { publish(0); }
    uint64_t token() const noexcept { return id; }
    void detach() noexcept { pending = false; }
    void boundary() noexcept
    {
        publish(0);
        ordinal = total = 0;
    }

    // Entering the next header read ends the previous packet's gap.
    // An intervening control message is never charged to that packet.
    Row *begin() noexcept
    {
        const auto current = writer.active();
        if (!current && !id) return nullptr;
        const auto entered = now();
        publish(entered);
        if (row.body.sample_first && row.body.attempts)
            recv_sample_at = row.body.end + 1'000'000'000;
        if (id != current) {
            boundary();
            id = current;
            stream = sample_at = recv_sample_at = 0;
            // Once per activation, on the network thread.
            if (id) {
                pid = uint64_t(getpid());
                tid = thread_id();
            }
        }
        if (!id) return nullptr;
        row = {};
        row.pid = pid;
        row.tid = tid;
        row.header.start = entered;
        // Keep the legacy first-call sample independent of detailed video sampling.
        row.body.sample_first = entered >= recv_sample_at;
        return &row;
    }

    void complete(const Header &h, int fd) noexcept
    {
        if (!id || id != writer.active()) return;
        if (!ordinal) stream = writer.nextStream();
        row.stream = stream;
        row.ordinal = ++ordinal;
        row.media_end = total += sizeof(Header) + uint64_t(h.size);
        row.kind = h.type;
        row.sequence = h.sequence;
        row.timestamp = h.timestamp;
        row.body_bytes = h.size;
        pending = true;
        // At most once per second, immediately after reading a media body.
        if (row.body.end >= sample_at) {
            sample_at = row.body.end + 1'000'000'000;
            int value = 0;
            socklen_t len = sizeof value;
            if (!getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &value, &len) && len == sizeof value)
                row.rcvbuf = value;
            row.unread = unread_bytes(fd);
        }
    }
};
} // namespace fr::rx
