// AC-013. Exercise the same Windows greeting handler without linking any
// capture, audio or tray code. Both ends are IPv4 loopback on an OS-chosen port.
#include "../windows/negotiate.hpp"
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
struct Socket {
    SOCKET fd;
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
};

void require(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

void write_all(SOCKET fd, const char* data, int length)
{
    while (length > 0) {
        const int n = send(fd, data, length, 0);
        require(n > 0, "send failed");
        data += n;
        length -= n;
    }
}

void verify(std::string_view request, int expected, bool allowed = true)
{
    Socket listener{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(addr);
    auto* local = reinterpret_cast<sockaddr*>(&addr);
    require(bind(listener.fd, local, len) == 0 && listen(listener.fd, 1) == 0 &&
            getsockname(listener.fd, local, &len) == 0, "loopback listen failed");
    Socket client{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    require(connect(client.fd, local, len) == 0, "loopback connect failed");
    Socket server{accept(listener.fd, nullptr, nullptr)};
    require(server.fd != INVALID_SOCKET, "loopback accept failed");
    write_all(client.fd, request.data(), static_cast<int>(request.size()));
    require(shutdown(client.fd, SD_SEND) == 0, "request shutdown failed");

    struct Denied {};
    bool accepted = false;
    bool can_report = false;
    const fr::Header denied{fr::signature, fr::Error, 1, 0, 0, 0, 0, 0};
    try {
        accepted = fr::negotiate(server.fd, [&](int protocol) {
            can_report = protocol == 3;
            if (!allowed) throw Denied{};
        }, write_all);
    } catch (const Denied&) {
        if (can_report) {
            write_all(server.fd,reinterpret_cast<const char*>(&denied),sizeof(denied));
            write_all(server.fd,"!",1);
        }
    }
    require(accepted == (expected != 0), "unexpected greeting result");

    // A synthetic first video header serves as a byte boundary marker.
    const fr::Header header{fr::signature, fr::Video, 32, 6, 2, 1, 1, 0, 60, fr::profile(true, 2)};
    const auto* bytes = reinterpret_cast<const char*>(&header);
    if (accepted) write_all(server.fd, bytes, sizeof(header));
    require(shutdown(server.fd, SD_SEND) == 0, "response shutdown failed");

    std::string response;
    char buf[128];
    for (;;) {
        const int n = recv(client.fd, buf, sizeof(buf), 0);
        require(n >= 0, "response read failed");
        if (!n) break;
        response.append(buf, n);
    }
    std::string wanted;
    if (expected == 4) {
        const auto id = fr::identity(FR_VERSION, FR_BUILD);
        wanted.append(id.data(), id.size());
    }
    if (expected) wanted.append(bytes, sizeof(header));
    if (!allowed && request == fr::hello) {
        wanted.append(reinterpret_cast<const char*>(&denied),sizeof(denied));
        wanted.append("!");
    }
    require(response == wanted, "unexpected bytes before the first header");
}
} // namespace

int main()
{
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    int result = 0;
    try {
        verify("FrameRelay/3\n", 3);
        verify("FrameRelay/4\n", 4);
        verify("FrameRelay/5\n", 0);
        verify("FrameRelay/4", 0);
        verify("FrameRelay/3\n", 0, false);
        verify("FrameRelay/4\n", 0, false);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        result = 1;
    }
    WSACleanup();
    return result;
}
