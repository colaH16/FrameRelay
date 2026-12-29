#pragma once

#include "../common/wire.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>

namespace fr {

// AC-125. The UI can reserve a new endpoint without disturbing the worker.
// A save on the same endpoint keeps the socket even while the worker changes.
// Only the worker polls/accepts or invalidates an interrupted listener. The
// mutex serializes startup/retry with a simultaneous Save, never any media.
class Listener {
    std::mutex lock;
    SOCKET fd = INVALID_SOCKET;

public:
    const sockaddr_in local;
    explicit Listener(sockaddr_in address) : local(address) {}
    ~Listener() { if (fd != INVALID_SOCKET) closesocket(fd); }

    int ensure(SOCKET& ready)
    {
        if (local.sin_family != AF_INET || !fr::private_ip(ntohl(local.sin_addr.s_addr)))
            return WSAEADDRNOTAVAIL;
        std::lock_guard guard(lock);
        if (fd == INVALID_SOCKET) {
            const SOCKET candidate = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (candidate == INVALID_SOCKET)
                return WSAGetLastError();
            const BOOL exclusive = TRUE;
            if (setsockopt(candidate, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                           reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) ||
                bind(candidate, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) ||
                listen(candidate, 1)) {
                const int error = WSAGetLastError();
                closesocket(candidate);
                return error;
            }
            fd = candidate;
        }
        ready = fd;
        return 0;
    }

    void interrupted()
    {
        std::lock_guard guard(lock);
        if (fd != INVALID_SOCKET) closesocket(fd);
        fd = INVALID_SOCKET;
    }
};

using Binding = std::shared_ptr<Listener>;

inline Binding listener_for(const Binding& current, const sockaddr_in& local)
{
    if (current && current->local.sin_addr.s_addr == local.sin_addr.s_addr &&
        current->local.sin_port == local.sin_port)
        return current;
    return std::make_shared<Listener>(local);
}

// The candidate must stay open until ownership transfers to the new worker.
// On any failure, release it before showing a modal dialog.
template<class Save>
Binding reserve_and_save(const Binding& current, const sockaddr_in& local, int& error, Save save)
{
    auto ready = listener_for(current, local);
    SOCKET fd = INVALID_SOCKET;
    error = ready->ensure(fd);
    if (error || !save()) return {};
    return ready;
}

inline std::string listen_error(uint16_t number, int error)
{
    std::string text = "TCP " + std::to_string(number) + " (" + std::to_string(error) + ") ";
    if (error == WSAEADDRINUSE)
        return text + "Address already in use. Choose another port.";
    if (error == WSAEACCES)
        return text + "Access denied. Windows may have reserved this port. Choose another port.";
    if (error == WSAEADDRNOTAVAIL)
        return text + "Selected IPv4 address unavailable. Check the LAN adapter.";
    return text + "Cannot listen on the selected IPv4 address.";
}
} // namespace fr

void serve(std::stop_token, fr::Binding listener, sockaddr_in peer) noexcept;
