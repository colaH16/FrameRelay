// AC-013–017. Exercise the same Windows greeting handler without linking any
// capture, audio or tray code. Both ends are IPv4 loopback on an OS-chosen port.
#include "../windows/negotiate.hpp"
#include "../windows/listener.hpp"
#include "../windows/control.hpp"
#include "../windows/send_buffer.hpp"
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

// AC-125. Real exclusive listeners and a live connection on loopback.
// The OS selects ports here so this does not depend on a free default port.
void listener_changes()
{
    sockaddr_in requested{};
    requested.sin_family = AF_INET;
    requested.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int error = 0;
    auto current = fr::reserve_and_save({}, requested, error, [] { return true; });
    SOCKET fd = INVALID_SOCKET;
    require(current && !error && !current->ensure(fd), "missing prepared listener");
    sockaddr_in occupied{};
    auto* address = reinterpret_cast<sockaddr*>(&occupied);
    int len = sizeof(occupied);
    require(!getsockname(fd, address, &len) && occupied.sin_port, "missing assigned port");
    Socket client{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    require(!connect(client.fd, address, len), "prepared listener did not accept");
    Socket server{accept(fd, nullptr, nullptr)};
    require(server.fd != INVALID_SOCKET, "loopback accept failed");

    int writes = 0;
    const auto save = [&] { ++writes; return true; };
    // A separate bind to the assigned number must fail before persistence.
    auto conflict = fr::reserve_and_save(current, occupied, error, save);
    require(!conflict && (error == WSAEADDRINUSE || error == WSAEACCES) && !writes,
            "conflicting listener saved");
    auto invalid = requested;
    invalid.sin_addr.s_addr = htonl(INADDR_ANY);
    require(!fr::reserve_and_save(current, invalid, error, save) &&
            error == WSAEADDRNOTAVAIL && !writes, "wildcard listener saved");

    // Reserve another OS-assigned socket, then reject the write. Also fail
    // a save that would reuse the current socket. Keep serving in both cases.
    const auto fail = [&] { ++writes; return false; };
    require(!fr::reserve_and_save({}, requested, error, fail) && !error && writes == 1,
            "failed write kept a new listener");
    require(!fr::reserve_and_save(current, requested, error, fail) && !error && writes == 2,
            "failed write lost the old listener");
    write_all(server.fd, "live", 4);
    char data[4]{};
    require(recv(client.fd, data, 4, MSG_WAITALL) == 4 && std::string_view(data, 4) == "live",
            "active connection interrupted");
    auto reuse = fr::reserve_and_save(current, requested, error, save);
    SOCKET after = INVALID_SOCKET;
    require(reuse == current && !error && writes == 3 && !reuse->ensure(after) && fd == after,
            "same listener was rebound");
    Socket another{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    require(!connect(another.fd, address, len), "listener stopped accepting");
    Socket accepted{accept(after, nullptr, nullptr)};
    require(accepted.fd != INVALID_SOCKET, "lost listener after save");
    const auto denied = fr::listen_error(52110, WSAEACCES);
    const auto busy = fr::listen_error(42110, WSAEADDRINUSE);
    require(denied.find("52110 (10013) Access denied") != std::string::npos &&
            busy.find("42110 (10048) Address already in use") != std::string::npos,
            "listener errors indistinguishable");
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
    for (int protocol : {7,8}) {
        loopback([&](SOCKET client, SOCKET server) {
            fr::RequestReader reader;
            for (fr::Request q : {fr::Request{'U',1,1,0,0}, fr::Request{'V',2,1,0,0}}) {
                write_all(client,reinterpret_cast<const char*>(&q),sizeof(q));
                if (protocol==7) { expect_invalid(reader,server,protocol); return; }
                require(read_command(reader,server,protocol).op==q.op,"wrong reconnect action");
            }
            write_all(client,reinterpret_cast<const char*>(&refresh),sizeof(refresh));
            expect_invalid(reader,server,protocol);
        });
    }
    for (int protocol : {3,4,5,6,7,8}) {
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
    for (int proto : {5,6,7}) loopback([&](SOCKET client, SOCKET server) {
        fr::RequestReader reader;
        const int len=static_cast<int>(fr::request_size(proto));
        auto command=apply;
        if (proto>=6) command.capture=2;
        if (proto==7) command.cursors=3;
        const auto* bytes=reinterpret_cast<const char*>(&refresh);
        write_all(client,bytes,1);
        require(reader.read(server,proto,500).op==0,"partial command accepted");
        write_all(client,bytes+1,len-1);
        write_all(client,reinterpret_cast<const char*>(&command),len);
        require(read_command(reader,server,proto).op=='R',"missing refresh");
        auto q=read_command(reader,server,proto);
        require(q.op=='A' && q.id==2 && q.mbps==8000 && q.fps==60 && q.capture==command.capture && q.cursors==command.cursors,"missing apply");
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
    for (const auto& bad : {fr::Request{'A',1,1,8000,60,2,4}, fr::Request{'R',1,0,0,0,0,1}}) {
        loopback([&](SOCKET client, SOCKET server) {
            fr::RequestReader reader;
            write_all(client,reinterpret_cast<const char*>(&bad),sizeof(bad));
            expect_invalid(reader,server,7);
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

int send_buffer_size(SOCKET fd)
{
    int bytes=0, len=sizeof(bytes);
    require(getsockopt(fd,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&bytes),&len)==0,
            "send buffer query failed");
    return bytes;
}

void send_buffers()
{
    using namespace fr::send_buffer;
    int calls=0;
    // Automatic mode never touches the socket.
    loopback([&](SOCKET, SOCKET server) {
        Trial off;
        const int before=send_buffer_size(server);
        require(off.prepare(server,[&](SOCKET,int) { ++calls; return Attempt{}; }) && !calls &&
                !off.active() && off.text().empty() && off.state()==State::automatic &&
                send_buffer_size(server)==before,"automatic buffer changed");
    });
    // Real options on accepted sockets, reapplied on each connection.
    for (uint32_t mib : {32u,128u,256u}) {
        Trial trial;
        trial.request(mib);
        for (int connection=0; connection<2; ++connection) {
            loopback([&](SOCKET client, SOCKET server) {
                const bool ready=trial.prepare(server,apply);
                std::printf("%s\n",trial.text().c_str());
                require(ready && trial.state()==State::applied &&
                        trial.effective()>=static_cast<int>(mib<<20) &&
                        trial.effective()==send_buffer_size(server),"large send buffer not effective");
                write_all(server,"media",5);
                char data[5]{};
                require(recv(client,data,5,MSG_WAITALL)==5 && std::string_view(data,5)=="media",
                        "send after buffer change failed");
            });
            trial.disconnected();
            require(trial.state()==State::pending && trial.effective()==-1,"stale effective buffer");
        }
    }
    const auto invalid=apply(INVALID_SOCKET,32<<20);
    require(invalid.failed && invalid.error==WSAENOTSOCK,"socket error lost");

    // A failure closes after identity and before media. Later connections
    // stay automatic, without another attempt.
    const Attempt failures[]={{"setsockopt",WSAENOBUFS},{"getsockopt",WSAEINVAL},{nullptr,0,65536}};
    const char* reasons[]={"setsockopt error 10055","getsockopt error 10022","only 65536 bytes"};
    for (int i=0; i<3; ++i) {
        Trial trial;
        trial.request(128);
        calls=0;
        for (int connection=0; connection<3; ++connection) {
            loopback([&](SOCKET client, SOCKET server) {
                const int before=send_buffer_size(server);
                write_all(client,fr::hello6,13);
                require(fr::negotiate(server,[](int) {},write_all),"trial greeting failed");
                const bool ready=trial.prepare(server,[&](SOCKET,int) { ++calls; return failures[i]; });
                require(ready==(connection!=0) && calls==1,"send buffer retry loop");
                require(send_buffer_size(server)==before,"fallback socket changed");
                require(trial.state()==State::fallback && trial.effective()==-1 &&
                        trial.text().find(reasons[i])!=std::string::npos,"missing fallback reason");
                require(shutdown(server,SD_SEND)==0,"fallback shutdown failed");
                const auto id=fr::identity(FR_VERSION,FR_BUILD);
                std::string reply(id.size(),'\0');
                const int size=static_cast<int>(reply.size());
                char extra;
                require(recv(client,reply.data(),size,MSG_WAITALL)==size &&
                        reply==std::string(id.data(),id.size()) &&
                        recv(client,&extra,1,0)==0,"fallback must close after identity");
            });
            trial.disconnected();
        }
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
        verify(fr::hello7, 7);
        verify(fr::hello7, 0, false);
        verify(fr::hello8, 8);
        verify(fr::hello8, 0, false);
        verify("FrameRelay/9\n", 0);
        verify("FrameRelay/4", 0);
        verify("FrameRelay/3\n", 0, false);
        verify("FrameRelay/4\n", 0, false);
        verify("FrameRelay/5\n", 0, false);
        listener_changes();
        commands();
        send_buffers();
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
