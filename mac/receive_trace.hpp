#pragma once
#include "trace_writer.hpp"
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <algorithm>
#include <cerrno>
#include <mutex>
#include <time.h>

namespace fr::rx {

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

// The same recv loop is used with tracing off. Time inside recv includes
// copying and scheduling as well as waiting for bytes.
inline bool read_all(int fd, void *buffer, size_t bytes, Read *part = nullptr)
{
    auto *p = static_cast<uint8_t *>(buffer);
    const auto total = bytes;
    if (part && !part->start) part->start = now();
    while (bytes) {
        const bool sample = part && part->sample_first && !part->attempts;
        int64_t cpu_before = -1;
        if (sample) {
            part->unread_before = unread_bytes(fd);
            cpu_before = thread_cpu_time();
        }
        const auto begin = part ? now() : 0;
        auto n = recv(fd, p, bytes, 0);
        const bool interrupted = n < 0 && errno == EINTR;
        if (part) {
            part->end = now();
            const auto ns = part->end - begin;
            part->inside += ns;
            ++part->attempts;
            if (!part->longest_call || ns > part->longest) {
                part->longest = ns;
                part->longest_call = part->attempts;
                part->longest_offset = total - bytes;
                part->longest_request = bytes;
                part->longest_return = n;
            }
            if (sample) {
                const auto cpu_after = thread_cpu_time();
                part->sample_wall = ns;
                if (cpu_before >= 0 && cpu_after >= cpu_before)
                    part->sample_cpu = cpu_after - cpu_before;
                part->unread_after = unread_bytes(fd);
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
    return true;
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
        }
        if (!id) return nullptr;
        row = {};
        row.header.start = entered;
        // Sample the first recv of at most one body per second. Socket and
        // thread CPU queries stay out of all other recv calls.
        row.body.sample_first = entered >= recv_sample_at;
        return &row;
    }

    void complete(const Header &h, int fd) noexcept
    {
        if (!id || id != writer.active()) return;
        if (!ordinal) ++stream;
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
