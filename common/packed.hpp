#pragma once
#include "wire.hpp"
#include <cstring>
#include <vector>

namespace fr {
// Expand one 160-bit lane to the high ten bits of sixteen P010 words.
inline void expand(const uint8_t* src, uint16_t* dst, unsigned count) {
    uint32_t words[6]{};
    std::memcpy(words,src,20);
    for (unsigned i=0;i<count;i++) {
        unsigned pos=i*10, j=pos/32;
        uint64_t pair=words[j] | (uint64_t(words[j+1])<<32);
        dst[i]=uint16_t((pair>>(pos%32))<<6);
    }
}
// Caller validates header before allocation. Two Y rows followed by CbCr per tile.
template<class Buffer>
inline void unpack(const uint8_t* src,uint32_t w,uint32_t h,Buffer& out) {
    out.resize(size_t(w)*h*3/2);
    for(unsigned y=0;y<h;y+=2) {
        auto *top=out.data()+y*w;
        auto *uv=out.data()+w*h+(y/2)*w;
        for(unsigned x=0;x<w;x+=16,src+=60) {
            auto n=w-x<16?w-x:16u;
            expand(src,top+x,n);
            expand(src+20,top+x+w,n);
            expand(src+40,uv+x,n);
        }
    }
}
}
