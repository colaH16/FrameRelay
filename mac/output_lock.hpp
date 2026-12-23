#pragma once

#include <cstdio>
#include <chrono>
#include <thread>

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace fr::upgrade {

namespace detail {

// The kernel drops these locks when the process dies, so a crash cannot leave a stale status.
// Each PID gets 65536 possible status bytes plus a separate request byte.
// A publisher holds exactly one status byte. Its offset changes with each
// sample. No data is written to disk and a dead or stalled UI cannot reply.
inline constexpr off_t slots = 65536;
inline struct flock pid_range(pid_t pid, short type) noexcept
{
    struct flock range = {};
    range.l_start = static_cast<off_t>(pid) * (slots + 1);
    range.l_len = slots;
    range.l_type = type;
    range.l_whence = SEEK_SET;
    return range;
}

inline struct flock request_byte(pid_t pid) noexcept
{
    auto range = pid_range(pid, F_WRLCK);
    range.l_start += slots;
    range.l_len = 1;
    return range;
}

inline bool lock_path(char (&path)[PATH_MAX]) noexcept
{
    char dir[PATH_MAX];
    const size_t size = ::confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir));
    if (size < 2 || size > sizeof(dir) || dir[0] != '/')
        return false;
    struct stat st = {};
    if (::stat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 022) != 0)
        return false;
    const int length = std::snprintf(path, sizeof(path), "%s/fr-upgrade-output.lock", dir);
    return length > 0 && static_cast<size_t>(length) < sizeof(path);
}

// Also checks that the path still names this inode: the system may purge old temporary files.
inline bool valid_file(int fd, const char *path) noexcept
{
    struct stat file = {}, entry = {};
    return ::fstat(fd, &file) == 0 && ::lstat(path, &entry) == 0 && S_ISREG(file.st_mode) &&
           file.st_uid == ::geteuid() && file.st_nlink == 1 && (file.st_mode & 07777) == 0600 &&
           file.st_dev == entry.st_dev && file.st_ino == entry.st_ino;
}

inline constexpr int open_flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY;

} // namespace detail

// Use one instance per process: closing any descriptor for the file drops all of the process's locks.
// The caller serializes publish() and close().
class OutputLock {
public:
    OutputLock() noexcept = default;
    ~OutputLock() { close(); }
    OutputLock(const OutputLock &) = delete;
    OutputLock &operator=(const OutputLock &) = delete;

    // Any failure releases the lock, which readers treat as not idle.
    void publish(bool idle) noexcept
    {
        char path[PATH_MAX];
        if (!detail::lock_path(path)) {
            close();
            return;
        }
        if (fd_ >= 0 && !detail::valid_file(fd_, path))
            close();
        if (fd_ < 0)
            fd_ = ::open(path, O_RDWR | O_CREAT | detail::open_flags, 0600);
        if (fd_ < 0)
            return;
        struct flock range = detail::pid_range(::getpid(), idle ? F_RDLCK : F_WRLCK);
        auto clear = detail::pid_range(::getpid(), F_UNLCK);
        range.l_start += (++sequence_ % detail::slots);
        range.l_len = 1;
        if (!detail::valid_file(fd_, path) || ::fcntl(fd_, F_SETLK, &clear) != 0 ||
            ::fcntl(fd_, F_SETLK, &range) != 0)
            close();
    }

    // One nonblocking kernel query per timer tick while OBS is open.
    bool requested() const noexcept
    {
        if (fd_ < 0)
            return false;
        auto probe = detail::request_byte(::getpid());
        return ::fcntl(fd_, F_GETLK, &probe) == 0 && probe.l_type == F_WRLCK;
    }

    // The file is left in place; unlinking it could split instances across two inodes.
    void close() noexcept
    {
        if (fd_ < 0)
            return;
        struct flock range = detail::pid_range(::getpid(), F_UNLCK);
        (void)::fcntl(fd_, F_SETLK, &range);
        (void)::close(fd_);
        fd_ = -1;
    }

private:
    int fd_ = -1;
    unsigned sequence_ = 0;
};

// Ask for a new observation, not just the last frontend event. A busy,
// stale, ambiguous or missing response cannot authorize a quit.
inline bool fresh_idle_for(pid_t pid) noexcept
{
    if (pid <= 0 || pid == ::getpid())
        return false;
    char path[PATH_MAX];
    if (!detail::lock_path(path))
        return false;
    const int fd = ::open(path, O_RDWR | detail::open_flags);
    if (fd < 0)
        return false;
    auto probe = detail::request_byte(pid);
    auto before = detail::pid_range(pid, F_WRLCK);
    bool idle = false;
    if (detail::valid_file(fd, path) && ::fcntl(fd, F_GETLK, &before) == 0 &&
        before.l_type != F_UNLCK && before.l_pid == pid && ::fcntl(fd, F_SETLK, &probe) == 0) {
        for (int i = 0; i < 18; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            auto now = detail::pid_range(pid, F_WRLCK);
            if (::fcntl(fd, F_GETLK, &now) != 0 || now.l_type == F_UNLCK || now.l_pid != pid)
                break;
            if (now.l_start != before.l_start) {
                idle = now.l_type == F_RDLCK && detail::valid_file(fd, path);
                break;
            }
        }
    }
    (void)::close(fd);
    return idle;
}

} // namespace fr::upgrade
