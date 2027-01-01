// AC-013. Protocol 4 adds one fixed-size identity before the v3 media stream.
#pragma once
#include "wire.hpp"
#include <array>
#include <string_view>

namespace fr {
inline constexpr char hello4[] = "FrameRelay/4\n";
inline constexpr char hello5[] = "FrameRelay/5\n";
inline constexpr char hello6[] = "FrameRelay/6\n";
inline constexpr char hello7[] = "FrameRelay/7\n";
inline constexpr char hello8[] = "FrameRelay/8\n";
static_assert(sizeof(hello8) == sizeof(hello));
static_assert(sizeof(hello7) == sizeof(hello));
static_assert(sizeof(hello6) == sizeof(hello));
static_assert(sizeof(hello5) == sizeof(hello));
static_assert(sizeof(hello4) == sizeof(hello));
constexpr int protocol(std::string_view request) {
    return request == hello8 ? 8 : request == hello7 ? 7 : request == hello6 ? 6 : request == hello5 ? 5 : request == hello4 ? 4 : request == hello ? 3 : 0;
}

// The fields are NUL-padded ASCII. No untrusted text reaches the OBS UI.
using Identity = std::array<char,48>;
constexpr Identity identity(std::string_view version, std::string_view build) {
    Identity out{};
    if (version.empty() || version.size() >= 20 || build.empty() || build.size() >= 20) return {};
    std::string_view("FR-ID/4\n").copy(out.data(), 8);
    version.copy(out.data()+8, version.size());
    build.copy(out.data()+28, build.size());
    return out;
}

constexpr bool parse_identity(const Identity& msg, std::string_view& version, std::string_view& build) {
    auto field = [&](size_t offset) {
        std::string_view bytes(msg.data()+offset,20);
        return bytes.substr(0,bytes.find('\0'));
    };
    auto v=field(8), b=field(28);
    if (v.empty() || b.empty() || v.size()==20 || b.size()==20 || identity(v,b)!=msg) return false;
    auto digits=[](std::string_view x) {
        return !x.empty() && x.find_first_not_of("0123456789")==std::string_view::npos;
    };
    if (b!="local" && (!digits(b) || b.front()=='0')) return false;
    auto rest=v;
    for (int i=0;i<2;i++) {
        auto pos=rest.find('.');
        if (pos==std::string_view::npos || !digits(rest.substr(0,pos))) return false;
        rest.remove_prefix(pos+1);
    }
    if (!digits(rest)) return false;
    version=v;
    build=b;
    return true;
}
}
