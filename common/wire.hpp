// FrameRelay adapts xObsBeam's plane and timestamp model.
// Copyright (c) 2023-2024 YorVeX. See LICENSE-Beam. Not wire-compatible with Beam.
#pragma once
#include <bit>
#include <cstdint>
#include <deque>
#include <utility>

namespace fr {
static_assert(std::endian::native == std::endian::little);
inline constexpr uint16_t port = 52110;
inline constexpr char hello[] = "FrameRelay/2\n";
inline constexpr uint32_t signature = 0x32525246;
enum Kind : uint32_t { None = 0, Video = 1, Audio = 2, Error = 3, Packed = 4, Speed = 5, Blocked = 6 };
struct Header {
    uint32_t magic, type, size, width, height, frames;
    uint64_t timestamp, sequence;
    uint32_t fps = 0, reserved = 0;
};
static_assert(sizeof(Header)==48);
inline constexpr uint32_t sample_rate=48000, channels=8;
inline constexpr uint32_t audio_frame=channels*sizeof(float);

constexpr bool private_ip(uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 ||
           (ip >> 16) == 0xc0a8 || ip == 0x7f000001;
}
constexpr bool dimensions(uint32_t w, uint32_t h) {
    return w>=2 && h>=2 && w<=16384 && h<=16384 && !(w&1);
}
// Beam v210 uses 6-pixel groups without MOV's extra 48-pixel padding.
constexpr uint32_t stride(uint32_t w) { return ((w+5)/6)*16; }
constexpr uint32_t bytes(uint32_t mode, uint32_t w, uint32_t h) {
    if (!dimensions(w,h)) return 0;
    if (mode==Video) return stride(w)*h;
    if (mode==Packed && !(h&1)) return ((w+15)/16)*60*(h/2);
    return 0;
}
constexpr uint64_t bps(uint32_t mode,uint32_t w,uint32_t h,uint32_t fps) {
    // Reserve a boundary frame for jitter plus PCM, delivery skew and headers.
    return 8ULL*((fps+1ULL)*(bytes(mode,w,h)+sizeof(Header)) +
                 (sample_rate+sample_rate/8)*audio_frame + 1000*sizeof(Header));
}
constexpr Kind choose(uint32_t w,uint32_t h,uint32_t fps,uint32_t mbps) {
    if (!fps || fps>240 || !mbps || mbps>100000) return None;
    for (auto mode : {Video,Packed})
        if (bytes(mode,w,h) && bytes(mode,w,h)<=64u*1024*1024 && bps(mode,w,h,fps)<=mbps*1'000'000ULL) return mode;
    return None;
}
constexpr bool valid(const Header &p) {
    if (p.magic!=signature || p.reserved) return false;
    switch (p.type) {
    case Video: case Packed:
        return p.fps && p.fps<=240 && p.size && p.size==bytes(p.type,p.width,p.height) &&
               p.size<=64u*1024*1024 && p.frames==1 && p.timestamp;
    case Audio:
        return !p.width && !p.height && p.frames && p.frames<=sample_rate/4 &&
               p.size==p.frames*audio_frame && p.timestamp;
    case Error: case Blocked:
        return !p.width && !p.height && !p.frames && p.size && p.size<=1024;
    case Speed:
        return !p.width && !p.height && !p.frames && !p.size;
    default: return false;
    }
}

class Budget {
    std::deque<std::pair<uint64_t,uint32_t>> window;
    uint64_t total=0;
    const uint64_t max_bytes;
public:
    explicit Budget(uint32_t mbps) : max_bytes(mbps*125000ULL) {}
    bool accept(uint64_t now_ns,uint32_t size) {
        while (!window.empty() && now_ns-window.front().first>=1'000'000'000ULL) {
            total-=window.front().second;
            window.pop_front();
        }
        if (total+size>max_bytes) return false;
        total+=size;
        window.emplace_back(now_ns,size);
        return true;
    }
};
}
