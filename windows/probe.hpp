#pragma once
#include "../common/wire.hpp"
#include "wgc_trial.hpp"
#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

namespace fr::trial {
// AC-041. Y, Cb and Cr are all 512. Build a constant tile, never a
// thumbnail, texture or stale video buffer. Both probes send identical bytes.
inline void grey(std::vector<uint8_t>& out,bool packed,uint32_t width,uint32_t height) {
    const auto n=fr::bytes(packed?fr::Packed:fr::Video,width,height);
    if (!n || n>64u*1024*1024) throw std::runtime_error("Invalid probe dimensions");
    constexpr std::array<uint8_t,5> dense{0,2,8,32,128};
    constexpr std::array<uint8_t,4> v210{0,2,8,32};
    out.resize(n);
    auto fill=[&](auto tile) {
        std::copy(tile.begin(),tile.end(),out.begin());
        for (size_t used=tile.size();used<n;used*=2)
            std::copy_n(out.begin(),(std::min)(used,size_t(n)-used),out.begin()+used);
    };
    if (packed) fill(dense);
    else fill(v210);
}

// Return each frame before requesting the next. A busy producer cannot
// starve audio or the send deadline. No frame escapes the polling thread.
template<class Next,class Release>
uint64_t drain_probe(Next next, Release release) {
    uint64_t count=0;
    for (;count<8;++count) {
        auto frame=next();
        if (!frame) break;
        release(std::move(frame));
    }
    return count;
}
} // namespace fr::trial
