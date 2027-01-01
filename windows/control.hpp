#pragma once
#include <winsock2.h>
#include <windows.h>
#include <chrono>
#include <string>
#include "../common/control.hpp"

namespace fr {
struct Disconnect {};

// AC-014. One reader per negotiated connection. Never wait for the remainder
// of a request or consume bytes from the next one. op == 0 means no command.
class RequestReader {
    Request pending{};
    int used=0;
    uint32_t next=1;
    std::chrono::steady_clock::time_point deadline{};
public:
    Request read(SOCKET fd, int protocol, int timeout=0) {
        WSAPOLLFD p{fd,POLLRDNORM,0};
        int ready=WSAPoll(&p,1,timeout);
        if (used && std::chrono::steady_clock::now()>=deadline) throw Disconnect{};
        if (!ready) return {};
        if (ready<0 || !(p.revents&POLLRDNORM)) throw Disconnect{};
        // Legacy media-only peers can send only the single-byte speed request.
        const int length=protocol>=5 ? static_cast<int>(request_size(protocol)) : 1;
        auto* bytes=reinterpret_cast<char*>(&pending);
        int n=recv(fd,bytes+used,length-used,0);
        if (n<=0) throw Disconnect{};
        if (!used) {
            if (bytes[0]=='B' && n==1) return {'B',0,0,0,0};
            // AC-177. 'U' and 'V' reconnect one medium, from protocol 8 only.
            const bool restart=protocol==8 && (bytes[0]=='U' || bytes[0]=='V');
            if (protocol<5 || (bytes[0]!='A' && bytes[0]!='R' && !restart)) throw Disconnect{};
            deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        }
        used+=n;
        if (used<length) return {};
        if (!valid_request(pending,protocol) || pending.id!=next) throw Disconnect{};
        ++next;
        used=0;
        return pending;
    }
};

// Restrict the wire representation to the existing friendly label and specs.
// A driver that supplies a device path instead of a friendly name is redacted.
inline void device_text(char (&out)[512], std::wstring text) {
    const auto name=text.substr(0,text.find_first_of(L"\r\n"));
    if (name.find_first_of(L"\\{}")!=std::wstring::npos ||
        name.starts_with(L"/") || name.find(L":/")!=std::wstring::npos)
        text.replace(0,name.size(),L"Name unavailable");
    for (auto& c : text)
        if (c<L' ' || (c>=0x7f && c<=0x9f) || (c>=0x2028 && c<=0x202e) ||
            (c>=0x2066 && c<=0x2069) || c==L'<' || c==L'>' || c==L'&') c=L' ';
    // At most 170 UTF-16 code units fit even at three bytes per unit.
    if (text.size()>170) {
        text.resize(170);
        if (text.back()>=0xd800 && text.back()<=0xdbff) text.pop_back();
    }
    if (!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.c_str(),-1,out,512,nullptr,nullptr) || !out[0]) {
        std::memset(out,0,sizeof(out));
        std::memcpy(out,"Unavailable",sizeof("Unavailable"));
    }
}
} // namespace fr
