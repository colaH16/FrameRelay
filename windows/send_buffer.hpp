#pragma once
#include <winsock2.h>
#include <cstdint>
#include <string>

// Process-only SO_SNDBUF experiment. Absent by default: no socket call is made
// and Windows keeps sizing the send buffer automatically.
namespace fr::send_buffer {
// Numeric values are written to the packet trace.
enum class State : int { automatic=0, applied=1, fallback=2, pending=3 };

struct Attempt {
    const char* failed=nullptr;
    int error=0;
    int effective=-1; // SO_SNDBUF readback. A limit, never queued bytes.
};
inline Attempt apply(SOCKET s, int bytes) noexcept {
    if (setsockopt(s,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<const char*>(&bytes),sizeof(bytes)))
        return {"setsockopt",WSAGetLastError()};
    int actual=0, len=sizeof(actual);
    if (getsockopt(s,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&actual),&len))
        return {"getsockopt",WSAGetLastError()};
    if (len!=sizeof(actual) || actual<0) return {"getsockopt",WSAEINVAL};
    return {nullptr,0,actual};
}

// Configured before the worker starts, then used only by the serving thread.
// The first failure latches automatic mode until the process exits.
class Trial {
    uint32_t mib=0;
    State now=State::automatic;
    int actual=-1;
    std::string reason;
public:
    void request(uint32_t value) {
        mib=value;
        now=value ? State::pending : State::automatic;
        actual=-1;
        reason.clear();
    }
    bool active() const noexcept { return mib!=0; }
    State state() const noexcept { return now; }
    int requested() const noexcept { return static_cast<int>(mib<<20); }
    int effective() const noexcept { return now==State::applied ? actual : -1; }

    // On false the caller must close this socket: a set SO_SNDBUF cannot be
    // returned to automatic. The next accepted socket is left untouched.
    template<class Apply> bool prepare(SOCKET s, Apply set) {
        if (!mib || now==State::fallback) return true;
        const Attempt result=set(s,requested());
        if (!result.failed && result.effective>=requested()) {
            actual=result.effective;
            now=State::applied;
            return true;
        }
        now=State::fallback;
        reason=result.failed ? std::string(result.failed)+" error "+std::to_string(result.error)
                             : "only "+std::to_string(result.effective)+" bytes effective";
        return false;
    }
    void disconnected() noexcept {
        if (now==State::applied) now=State::pending;
    }
    std::string text() const {
        if (!mib) return {};
        const auto size=std::to_string(mib)+" MiB";
        if (now==State::applied)
            return "Send buffer: "+size+" requested, "+std::to_string(actual>>20)+" MiB effective";
        if (now==State::fallback)
            return "Send buffer: Windows automatic. "+size+" failed ("+reason+")";
        return "Send buffer: "+size+" requested, waiting for connection";
    }
};
inline Trial trial;
} // namespace fr::send_buffer
