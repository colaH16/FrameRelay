// FrameRelay's raw media profile adapts xObsBeam's plane and timestamp model.
// Copyright (c) 2023-2024 YorVeX. See LICENSE-Beam. Not wire-compatible with Beam.
#pragma once
#include <bit>
#include <cstdint>
#include <deque>
#include <utility>

namespace fr {
static_assert(std::endian::native == std::endian::little);
inline constexpr uint16_t port = 52110;
inline constexpr char hello[] = "FrameRelay/1\n";
inline constexpr uint32_t signature = 0x31525246;
enum Kind : uint32_t { Video = 1, Audio = 2, Error = 3 };
struct Header {
    uint32_t magic, type, size, width, height, frames;
    uint64_t timestamp, sequence;
};
static_assert(sizeof(Header) == 40);
inline constexpr uint64_t limit = 8'000'000'000ULL;
inline constexpr uint32_t fps = 60, sample_rate = 48000, channels = 8;
inline constexpr uint32_t audio_frame = channels * sizeof(float);

constexpr bool private_ip(uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 ||
           (ip >> 16) == 0xc0a8 || ip == 0x7f000001;
}

// Beam uses only whole 6-pixel v210 groups, not the MOV 48-pixel alignment.
constexpr uint32_t stride(uint32_t w) { return ((w + 5u) / 6u) * 16u; }
constexpr uint64_t bps(uint32_t w, uint32_t h) {
    // Reserve a boundary frame for scheduling jitter in a rolling one-second window.
    return 8ULL * ((fps + 1) * (uint64_t(stride(w)) * h + sizeof(Header)) +
                   sample_rate * audio_frame + 1000 * sizeof(Header));
}
constexpr bool dimensions(uint32_t w, uint32_t h) {
    return w >= 2 && h >= 1 && w <= 16384 && h <= 16384 && !(w & 1);
}
constexpr bool supported(uint32_t w, uint32_t h) {
    return dimensions(w,h) && bps(w,h) <= limit;
}
constexpr bool valid(const Header &p) {
    if (p.magic != signature) return false;
    switch (p.type) {
    case Video:
        return supported(p.width,p.height) && p.size == stride(p.width)*p.height &&
               p.frames == 1 && p.timestamp;
    case Audio:
        return !p.width && !p.height && p.frames && p.frames <= sample_rate/4 &&
               p.size == p.frames*audio_frame && p.timestamp;
    case Error:
        return !p.width && !p.height && !p.frames && p.size && p.size <= 1024;
    default: return false;
    }
}

// Enforce the media budget before queueing a whole packet, even after a stall.
class Budget {
    std::deque<std::pair<uint64_t,uint32_t>> window;
    uint64_t total = 0;
public:
    bool accept(uint64_t now_ns, uint32_t bytes) {
        while (!window.empty() && now_ns-window.front().first >= 1'000'000'000ULL) {
            total -= window.front().second;
            window.pop_front();
        }
        if (total + bytes > limit/8) return false;
        total += bytes;
        window.emplace_back(now_ns,bytes);
        return true;
    }
};
}
