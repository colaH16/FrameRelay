// Loopback measurement of SO_SNDBUF while the peer stops reading. Synthetic
// frames only. Timings are observations; only transfer errors fail the test.
#include "../windows/send_buffer.hpp"
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
using Ms=std::chrono::duration<double,std::milli>;
using Frame=std::vector<uint64_t>;
constexpr int frame_bytes=13'224'960;
constexpr uint32_t ticks=24;
constexpr auto pause=280ms;
constexpr auto interval=std::chrono::nanoseconds(1'000'000'000/60);

struct Unsupported : std::runtime_error { using std::runtime_error::runtime_error; };
struct Socket {
    SOCKET fd;
    ~Socket() { if (fd!=INVALID_SOCKET) closesocket(fd); }
};

void require(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }

void set(SOCKET fd, int level, int option, int value)
{
    require(!setsockopt(fd,level,option,reinterpret_cast<const char*>(&value),sizeof(value)),"socket option failed");
}

int get(SOCKET fd, int option)
{
    int value=0, len=sizeof(value);
    require(!getsockopt(fd,SOL_SOCKET,option,reinterpret_cast<char*>(&value),&len),"socket query failed");
    return value;
}

// The tick is repeated every 64 KiB over a fixed pattern.
void stamp(Frame& frame, uint32_t tick)
{
    for (size_t i=0; i<frame.size(); i+=8192) frame[i]=(uint64_t{tick}<<32)|i;
}

// Three frames of user memory; at most 24 frames can be queued in the kernel.
struct Buffers {
    Frame outgoing=Frame(frame_bytes/8), expected, incoming;
    Buffers()
    {
        for (size_t i=0; i<outgoing.size(); ++i) outgoing[i]=i*0x9E3779B97F4A7C15ull;
        expected=incoming=outgoing;
    }
};

std::string measure(uint32_t mib, const std::string& label, Buffers& data)
{
    Socket listener{socket(AF_INET,SOCK_STREAM,IPPROTO_TCP)};
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    int len=sizeof(addr);
    auto* local=reinterpret_cast<sockaddr*>(&addr);
    require(!bind(listener.fd,local,len) && !listen(listener.fd,1) &&
            !getsockname(listener.fd,local,&len),"loopback listen failed");
    Socket reader{socket(AF_INET,SOCK_STREAM,IPPROTO_TCP)};
    set(reader.fd,SOL_SOCKET,SO_RCVBUF,8<<20);
    set(reader.fd,SOL_SOCKET,SO_RCVTIMEO,2000);
    require(!connect(reader.fd,local,len),"loopback connect failed");
    Socket sender{accept(listener.fd,nullptr,nullptr)};
    require(sender.fd!=INVALID_SOCKET,"loopback accept failed");
    set(sender.fd,SOL_SOCKET,SO_SNDTIMEO,2000);
    set(sender.fd,IPPROTO_TCP,TCP_NODELAY,1);
    fr::send_buffer::Trial trial;
    trial.request(mib);
    if (!trial.prepare(sender.fd,fr::send_buffer::apply)) throw Unsupported(trial.text());
    const int send_size=get(sender.fd,SO_SNDBUF), receive_size=get(reader.fd,SO_RCVBUF);

    Clock::time_point start, resumed;
    std::barrier ready(2,[&]() noexcept { start=Clock::now(); });
    std::once_flag once;
    std::exception_ptr error;
    // The first error wins and unblocks the other side.
    auto guarded=[&](auto work) {
        try { work(); }
        catch (...) {
            std::call_once(once,[&] { error=std::current_exception(); });
            shutdown(sender.fd,SD_BOTH);
            shutdown(reader.fd,SD_BOTH);
        }
    };
    auto in_time=[&] { require(Clock::now()<start+5s,"case deadline exceeded"); };

    std::vector<uint32_t> sent, received;
    std::vector<Clock::time_point> finished;
    Clock::duration worst{};
    uint32_t skipped=0;
    uint64_t bytes=0;
    std::thread peer([&] { guarded([&] {
        ready.arrive_and_wait();
        std::this_thread::sleep_until(start+pause);
        resumed=Clock::now();
        auto* target=reinterpret_cast<char*>(data.incoming.data());
        for (int filled=0;;) {
            in_time();
            const int n=recv(reader.fd,target+filled,std::min(frame_bytes-filled,1<<20),0);
            require(n>=0,"receive failed");
            if (!n) { require(!filled,"truncated frame"); break; }
            bytes+=static_cast<uint64_t>(n);
            filled+=n;
            if (filled<frame_bytes) continue;
            const auto tick=static_cast<uint32_t>(data.incoming[0]>>32);
            stamp(data.expected,tick);
            require(!std::memcmp(target,data.expected.data(),frame_bytes),"corrupt frame");
            received.push_back(tick);
            filled=0;
        }
    }); });
    guarded([&] {
        ready.arrive_and_wait();
        for (uint32_t tick=0; tick<ticks; ++tick) {
            std::this_thread::sleep_until(start+tick*interval);
            in_time();
            if (Clock::now()>=start+(tick+1)*interval) { ++skipped; continue; }
            stamp(data.outgoing,tick);
            const auto* source=reinterpret_cast<const char*>(data.outgoing.data());
            const auto begin=Clock::now();
            for (int offset=0; offset<frame_bytes;) {
                const int n=send(sender.fd,source+offset,frame_bytes-offset,0);
                if (n<=0) {
                    const int code=WSAGetLastError();
                    const auto reason=std::format("send error {}",code);
                    if (code==WSAENOBUFS) throw Unsupported(reason);
                    throw std::runtime_error(reason);
                }
                offset+=n;
            }
            finished.push_back(Clock::now());
            worst=std::max(worst,finished.back()-begin);
            sent.push_back(tick);
        }
        require(!shutdown(sender.fd,SD_SEND),"shutdown failed");
    });
    peer.join();
    if (error) std::rethrow_exception(error);
    require(received==sent && bytes==uint64_t{frame_bytes}*sent.size(),"lost or reordered frames");
    const auto before=std::count_if(finished.begin(),finished.end(),[&](auto t) { return t<resumed; });
    return std::format("| {} | {} | {} | {:.1f} | {} | {:.1f} | {} | {} | {} | ok |\n",label,send_size,receive_size,
                       Ms(resumed-start).count(),before,Ms(worst).count(),skipped,sent.size(),bytes);
}

} // namespace

int main()
{
    WSADATA winsock{};
    if (WSAStartup(MAKEWORD(2,2),&winsock)) return 1;
    const bool fine_timer=timeBeginPeriod(1)==TIMERR_NOERROR;
    int result=0;
    try {
        std::string table="| Request | SO_SNDBUF | SO_RCVBUF | Reads resumed ms | Sends before resume | "
                          "Worst write ms | Ticks skipped | Frames sent | Bytes received | Result |\n"
                          "|---|---:|---:|---:|---:|---:|---:|---:|---:|---|\n";
        Buffers data;
        for (uint32_t mib : {0u,32u,128u,256u}) {
            const auto label=mib ? std::format("{} MiB",mib) : std::string("automatic");
            auto failed=[&](const char* kind, const char* reason) {
                table+=std::format("| {} | - | - | - | - | - | - | - | - | {}: {} |\n",label,kind,reason);
            };
            try { table+=measure(mib,label,data); }
            catch (const Unsupported& e) { failed("UNSUPPORTED",e.what()); }
            catch (const std::exception& e) { failed("FAILED",e.what()); result=1; break; }
        }
        std::fputs(table.c_str(),stdout);
    } catch (const std::exception& e) {
        std::fprintf(stderr,"%s\n",e.what());
        result=1;
    }
    if (fine_timer) timeEndPeriod(1);
    WSACleanup();
    return result;
}
