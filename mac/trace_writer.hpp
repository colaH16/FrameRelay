#pragma once

#include "trace_row.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace fr::rx {

// Stop collection independently of file I/O. A delayed observer of a
// previous session must never expire a newer session.
class Window {
    std::atomic<uint64_t> id{0}, deadline{0};
public:
    void open(uint64_t token, uint64_t until) noexcept {
        deadline.store(until);
        id.store(token);
    }
    void close() noexcept { id.store(0); }
    uint64_t active() noexcept {
        const auto current = id.load();
        return current ? check(current, now()) : 0;
    }
    uint64_t check(uint64_t token, uint64_t time) noexcept {
        if (time < deadline.load()) return id.load() == token ? token : 0;
        id.compare_exchange_strong(token, 0);
        return 0;
    }
};

// Records rows from one real-time producer to a private TSV file.
// start(), stop() and destruction are serialized by the owner; push() is called
// by a single producer thread, which must be joined before destruction.
class Writer final {
public:
    Writer() = default;
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    ~Writer() {
        stop();
        if (thread_.joinable()) thread_.join();
    }

    // Returns false if still busy, the duration is not positive, or setup fails.
    // File errors occur on the worker and are reported through failed().
    bool start(std::chrono::milliseconds duration = std::chrono::minutes(5)) noexcept {
        if (busy_.load() || duration <= std::chrono::milliseconds::zero() || duration > std::chrono::minutes(5)) return false;
        try {
            // busy_ is cleared last by the worker, so this join does not wait on I/O.
            if (thread_.joinable()) thread_.join();
            head_.store(0);
            tail_.store(0);
            lost_.store(0);
            written_.store(0);
            failed_.store(false);
            pendingLost_ = 0;
            streams_.store(0);
            // Random, so that parallel sources and processes stay distinct.
            do {
                session_ = (std::uint64_t(::arc4random() & 0x7fffffffu) << 32) | ::arc4random();
            } while (session_ == 0);

            const char* home = std::getenv("HOME");
            if (home == nullptr || home[0] != '/') {
                failed_.store(true);
                return false;
            }
            home_ = home;
            ready_.store(false);
            busy_.store(true);
            thread_ = std::thread([this] { run(); });
        } catch (...) {
            failed_.store(true);
            busy_.store(false);
            return false;
        }
        // Publish the session only once a worker exists to drain and close it.
        window_.open(++lastId_, now() + std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count());
        ready_.store(true);
        return true;
    }

    // Stops accepting rows; the worker drains and finishes asynchronously.
    void stop() noexcept { window_.close(); }

    std::uint64_t active() noexcept { return window_.active(); }
    bool busy() const noexcept { return busy_.load(); }
    bool failed() const noexcept { return failed_.load(); }
    std::uint64_t lost() const noexcept { return lost_.load(); }
    std::uint64_t written() const noexcept { return written_.load(); }

    // Shared by all cursors, so a reconnect cannot reuse a stream number.
    std::uint64_t nextStream() noexcept { return streams_.fetch_add(1) + 1; }

    // No waits, allocation, or I/O on the media thread.
    void push(std::uint64_t id, const Row& row) noexcept {
        if (id == 0 || active() != id) return;
        inPush_.store(true);
        // Recheck after announcing the push: either this sees the session closed,
        // or the closing worker sees inPush_ and waits.
        if (active() == id) {
            const std::uint64_t head = head_.load();
            if (head - tail_.load() >= kCapacity) {
                ++pendingLost_;
                lost_.fetch_add(1);
            } else {
                Slot& slot = ring_[static_cast<std::size_t>(head % kCapacity)];
                slot.row = row;
                slot.row.session = session_;
                slot.lostBefore = pendingLost_;
                pendingLost_ = 0;
                head_.store(head + 1);
            }
        }
        inPush_.store(false);
    }

private:
    static constexpr std::size_t kCapacity = 512;
    static constexpr std::chrono::milliseconds kPoll{10};

    static_assert(std::is_trivially_copyable_v<Row>);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);

    struct Slot {
        Row row;
        std::uint64_t lostBefore;
    };

    class Fd final {
    public:
        explicit Fd(int fd = -1) noexcept : fd_(fd) {}
        Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
        Fd(const Fd&) = delete;
        Fd& operator=(const Fd&) = delete;
        ~Fd() { if (fd_ >= 0) ::close(fd_); }

        explicit operator bool() const noexcept { return fd_ >= 0; }
        int get() const noexcept { return fd_; }
        // Never retried: the descriptor state is unspecified after an error.
        bool close() noexcept { return ::close(std::exchange(fd_, -1)) == 0; }

    private:
        int fd_;
    };

    static Fd openFile(const std::string& home) {
        const Fd logs(::open((home + "/Library/Logs").c_str(),
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!logs) return Fd();
        if (::mkdirat(logs.get(), "FrameRelay", 0700) != 0 && errno != EEXIST) return Fd();

        const Fd folder(::openat(logs.get(), "FrameRelay",
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        struct stat info {};
        if (!folder || ::fstat(folder.get(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid()) {
            return Fd();
        }

        for (int attempt = 0; attempt < 16; ++attempt) {
            std::array<char, 64> name{};
            std::snprintf(name.data(), name.size(), "receiver-%08x%08x.packets.tsv",
                          static_cast<unsigned>(::arc4random()),
                          static_cast<unsigned>(::arc4random()));
            const int fd = ::openat(folder.get(), name.data(),
                                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0) return Fd(fd);
            if (errno != EEXIST && errno != EINTR) break;
        }
        return Fd();
    }

    static bool writeAll(int fd, std::string_view data) noexcept {
        while (!data.empty()) {
            const ssize_t count = ::write(fd, data.data(), data.size());
            if (count > 0) {
                data.remove_prefix(static_cast<std::size_t>(count));
            } else if (count == 0 || errno != EINTR) {
                return false;
            }
        }
        return true;
    }

    // Closes the session and waits until the producer can no longer touch it.
    void closeSession() noexcept {
        window_.close();
        while (inPush_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    bool drain(int fd, std::string& batch) {
        const std::uint64_t end = head_.load();
        const std::uint64_t begin = tail_.load();
        if (begin == end) return true;
        batch.clear();
        for (std::uint64_t index = begin; index != end; ++index) {
            const Slot& slot = ring_[static_cast<std::size_t>(index % kCapacity)];
            batch += line(slot.row, slot.lostBefore);
            tail_.store(index + 1);
        }
        if (!writeAll(fd, batch)) return false;
        written_.fetch_add(end - begin);
        return true;
    }

    bool record() {
        Fd file = openFile(home_);
        if (!file || !writeAll(file.get(), columns())) return false;

        std::string batch;
        for (;;) {
            const bool closing = !active();
            if (closing) closeSession();
            if (!drain(file.get(), batch)) return false;
            if (closing) break;
            std::this_thread::sleep_for(kPoll);
        }

        // Surface delayed storage errors before marking the file as complete.
        if (::fsync(file.get()) != 0) return false;
        const std::string footer = "#end\t" + std::to_string(pendingLost_) + "\n";
        return writeAll(file.get(), footer) && file.close();
    }

    void run() noexcept {
        while (!ready_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        bool ok = false;
        try {
            ok = record();
        } catch (...) {
            // Reported through failed_ below.
        }
        if (!ok) {
            failed_.store(true);
            closeSession();
            // Rows accepted but never fully written count as lost.
            lost_.fetch_add(head_.load() - written_.load());
            tail_.store(head_.load());
        }
        busy_.store(false);  // Must remain the last access to shared state.
    }

    std::array<Slot, kCapacity> ring_{};
    std::atomic<std::uint64_t> head_{0};     // Next slot to fill; advanced by the producer.
    std::atomic<std::uint64_t> tail_{0};     // Next slot to drain; advanced by the worker.
    Window window_;
    std::atomic<std::uint64_t> lost_{0};
    std::atomic<std::uint64_t> written_{0};
    std::atomic<bool> inPush_{false};
    std::atomic<bool> ready_{false};
    std::atomic<bool> busy_{false};
    std::atomic<bool> failed_{false};
    std::uint64_t pendingLost_ = 0;          // Producer-owned while a session is active.
    std::uint64_t lastId_ = 0;               // Owner thread only.
    std::uint64_t session_ = 0;              // Constant while a session is active.
    std::atomic<std::uint64_t> streams_{0};
    std::string home_;
    std::thread thread_;
};

}  // namespace fr::rx
