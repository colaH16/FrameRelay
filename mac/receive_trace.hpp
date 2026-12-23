#pragma once
#include "trace_writer.hpp"
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <algorithm>
#include <cerrno>
#include <mutex>

namespace fr::rx {

// The same recv loop is used with tracing off. Time inside recv includes
// copying and scheduling as well as waiting for bytes.
inline bool read_all(int fd, void *buffer, size_t bytes, Read *part = nullptr)
{
    auto *p = static_cast<uint8_t *>(buffer);
    if (part && !part->start) part->start = now();
    while (bytes) {
        const auto begin = part ? now() : 0;
        auto n = recv(fd, p, bytes, 0);
        const bool interrupted = n < 0 && errno == EINTR;
        if (part) {
            part->end = now();
            const auto ns = part->end - begin;
            part->inside += ns;
            part->longest = std::max(ns, part->longest);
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
    uint64_t id{}, stream{}, ordinal{}, total{}, sample_at{};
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
        if (id != current) {
            boundary();
            id = current;
            stream = sample_at = 0;
        }
        if (!id) return nullptr;
        row = {};
        row.header.start = entered;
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
            if (!ioctl(fd, FIONREAD, &value)) row.unread = value;
        }
    }
};
} // namespace fr::rx
