// AC-013–017. Exercise the same Windows greeting handler without linking any
// capture, audio or tray code. Both ends are IPv4 loopback on an OS-chosen port.
#include "../windows/negotiate.hpp"
#include "../windows/control.hpp"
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

template<class Test>
void loopback(Test test)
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
    test(client.fd,server.fd);
}

void greeting(SOCKET client, SOCKET server, std::string_view request, int expected, bool allowed)
{
    write_all(client, request.data(), static_cast<int>(request.size()));
    require(shutdown(client, SD_SEND) == 0, "request shutdown failed");

    struct Denied {};
    bool accepted = false;
    bool can_report = false;
    const fr::Header denied{fr::signature, fr::Error, 1, 0, 0, 0, 0, 0};
    try {
        accepted = fr::negotiate(server, [&](int protocol) {
            require(protocol==fr::protocol(request),"wrong negotiated protocol");
            can_report = protocol == 3;
            if (!allowed) throw Denied{};
        }, write_all);
    } catch (const Denied&) {
        if (can_report) {
            write_all(server,reinterpret_cast<const char*>(&denied),sizeof(denied));
            write_all(server,"!",1);
        }
    }
    require(accepted == (expected != 0), "unexpected greeting result");

    // A synthetic first video header serves as a byte boundary marker.
    const fr::Header header{fr::signature, fr::Video, 32, 6, 2, 1, 1, 0, 60, fr::profile(true, 2)};
    const auto* bytes = reinterpret_cast<const char*>(&header);
    if (accepted) write_all(server, bytes, sizeof(header));
    require(shutdown(server, SD_SEND) == 0, "response shutdown failed");

    std::string response;
    char buf[128];
    for (;;) {
        const int n = recv(client, buf, sizeof(buf), 0);
        require(n >= 0, "response read failed");
        if (!n) break;
        response.append(buf, n);
    }
    std::string wanted;
    if (expected >= 4) {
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
void verify(std::string_view request, int expected, bool allowed=true)
{
    loopback([&](SOCKET client, SOCKET server) { greeting(client,server,request,expected,allowed); });
}

fr::Request read_command(fr::RequestReader& reader, SOCKET server, int protocol)
{
    for (size_t i=0; i<sizeof(fr::Request); ++i) {
        const auto command=reader.read(server,protocol,500);
        if (command.op) return command;
    }
    throw std::runtime_error("command timeout");
}

void expect_invalid(fr::RequestReader& reader, SOCKET server, int protocol)
{
    try { read_command(reader,server,protocol); }
    catch (const fr::Disconnect&) { return; }
    throw std::runtime_error("invalid command accepted");
}

void commands()
{
    const fr::Request refresh{'R',1,0,0,0}, apply{'A',2,1,8000,60};
    for (int protocol : {3,4,5,6}) {
        loopback([&](SOCKET client, SOCKET server) {
            fr::RequestReader reader;
            write_all(client,"B",1);
            require(read_command(reader,server,protocol).op=='B',"speed command failed");
            if (protocol<5) {
                write_all(client,reinterpret_cast<const char*>(&refresh),sizeof(refresh));
                expect_invalid(reader,server,protocol);
            }
        });
    }
    for (int proto : {5,6}) loopback([&](SOCKET client, SOCKET server) {
        fr::RequestReader reader;
        const int len=static_cast<int>(fr::request_size(proto));
        auto command=apply;
        if (proto==6) command.capture=2;
        const auto* bytes=reinterpret_cast<const char*>(&refresh);
        write_all(client,bytes,1);
        require(reader.read(server,proto,500).op==0,"partial command accepted");
        write_all(client,bytes+1,len-1);
        write_all(client,reinterpret_cast<const char*>(&command),len);
        require(read_command(reader,server,proto).op=='R',"missing refresh");
        auto q=read_command(reader,server,proto);
        require(q.op=='A' && q.id==2 && q.mbps==8000 && q.fps==60 && q.capture==command.capture,"missing apply");
        write_all(client,reinterpret_cast<const char*>(&command),len);
        expect_invalid(reader,server,proto); // duplicate id
    });
    // AC-026. Missing/invalid selection and extra bits in a refresh are errors.
    for (const auto& bad : {fr::Request{'A',1,1,8000,60,0},fr::Request{'A',1,1,8000,60,3},
                            fr::Request{'R',1,0,0,0,2}}) {
        loopback([&](SOCKET client, SOCKET server) {
            fr::RequestReader reader;
            write_all(client,reinterpret_cast<const char*>(&bad),sizeof(bad));
            expect_invalid(reader,server,6);
        });
    }
    const fr::Request invalid[]={{'X',1,0,0,0},{'R',1,0,1,0},{'A',1,0,8000,60},
                                 {'A',1,1,8000,241},apply};
    for (const auto& q : invalid) {
        loopback([&](SOCKET client, SOCKET server) {
            fr::RequestReader reader;
            write_all(client,reinterpret_cast<const char*>(&q),sizeof(q));
            expect_invalid(reader,server,5);
        });
    }
}

void labels()
{
    char buffer[512]{};
    fr::device_text(buffer,L"모니터 <A>&\r\nHDR");
    require(std::string_view(buffer)=="모니터  A    HDR","invalid UTF-8 label");
    fr::device_text(buffer,L"USB\\private\r\nStereo");
    require(std::string_view(buffer)=="Name unavailable  Stereo","path disclosed");
    fr::device_text(buffer,std::wstring(169,L'한')+L"😀");
    require(std::strlen(buffer)==169*3,"split UTF-16 pair");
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
        verify("FrameRelay/5\n", 5);
        verify("FrameRelay/6\n", 6);
        verify("FrameRelay/6\n", 0, false);
        verify("FrameRelay/7\n", 0);
        verify("FrameRelay/4", 0);
        verify("FrameRelay/3\n", 0, false);
        verify("FrameRelay/4\n", 0, false);
        verify("FrameRelay/5\n", 0, false);
        commands();
        labels();
    } catch (const fr::Disconnect&) {
        std::fprintf(stderr,"Unexpected control disconnect\n");
        result = 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        result = 1;
    }
    WSACleanup();
    return result;
}
