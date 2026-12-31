#pragma once
// AC-166. The synthetic patch of the pixel test, its conversion to the encoder
// input and the error counters. Portable integer arithmetic. The patch is a pure
// function of the position, so no picture ever has to be stored or loaded.
#include "compression_sps.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace fr41::pixel {

inline constexpr unsigned width=1920, height=1200;
inline constexpr unsigned chroma_width=width/2, chroma_height=height/2;

// Horizontal bands of equal height, from top to bottom.
//   0 dark steps of one 10-bit code   1 full gray ramp   2 bright ramp and peaks
//   3 saturated colour edges          4 ramp that already has 8-bit steps
inline constexpr unsigned region_count=5, band_height=height/region_count;
enum Region : unsigned { dark, gray, bright, color, stair };
static_assert(band_height%2==0);

// ---------------------------------------------------------------------------
// The original: 10-bit limited range 4:2:2, chroma co-sited with even pixels.

struct Code { int y, cb, cr; };

// PQ signal values with BT.2020 weights, as in the sender's shader.
constexpr Code encode(double r,double g,double b)
{
    const double luma=0.2627*r+0.6780*g+0.0593*b;
    return {static_cast<int>(64.5+876.0*luma),
            static_cast<int>(512.5+896.0*(b-luma)/1.8814),
            static_cast<int>(512.5+896.0*(r-luma)/1.4746)};
}

inline constexpr std::array<Code,8> palette{{
    encode(0.58,0,0), encode(0,0.58,0.58), encode(0,0.58,0), encode(0.58,0,0.58),
    encode(0,0,0.58), encode(0.58,0.58,0), encode(0.55,0.45,0.40), encode(0.35,0.40,0.50),
}};

// The odd cell size puts edges on even and on odd positions in both directions.
inline constexpr unsigned cell_width=61, cell_height=31;
constexpr const Code& color_at(unsigned x,unsigned y)
{
    return palette[(x/cell_width+y%band_height/cell_height)%palette.size()];
}

constexpr int source_luma(unsigned x,unsigned y)
{
    switch (y/band_height) {
    case dark:   return 64+static_cast<int>(x/15);
    case gray:   return 64+static_cast<int>(x*876/(width-1));
    case bright:
        if (x/64%4==0 && y%band_height/60%2==0) return 940;
        return 640+static_cast<int>(x*300/(width-1));
    case color:  return color_at(x,y).y;
    default:     return 4*static_cast<int>(16+x*219/(width-1));
    }
}

// component: 0 Cb, 1 Cr. x counts chroma samples, y rows of the picture.
constexpr int source_chroma(unsigned x,unsigned y,unsigned component)
{
    if (y/band_height!=color) return 512;
    const auto at=[&](unsigned column) {
        const auto& code=color_at(column,y);
        return component ? code.cr : code.cb;
    };
    const unsigned center=2*x;
    return (at(center ? center-1 : 0)+2*at(center)+at(center+1)+2)/4;
}

// ---------------------------------------------------------------------------
// The encoder input: 4:2:0, chroma co-sited with the top left pixel of each 2x2
// group (vertical 1-2-1). Filter and depth are rounded once, together.

constexpr int input_luma(unsigned x,unsigned y,unsigned depth)
{
    const int value=source_luma(x,y);
    return depth==10 ? value : (value+2)/4;
}
constexpr int input_chroma(unsigned x,unsigned row,unsigned component,unsigned depth)
{
    const unsigned y=2*row;
    const int sum=source_chroma(x,y ? y-1 : 0,component)+2*source_chroma(x,y,component)+
        source_chroma(x,y+1,component);
    return depth==10 ? (sum+2)/4 : (sum+8)/16;
}

// Code values, not the padded words of P010.
struct Planes {
    std::vector<std::uint16_t> luma, chroma; // chroma: Cb Cr pairs.
    void allocate() {
        luma.resize(std::size_t{width}*height);
        chroma.resize(std::size_t{width}*chroma_height);
    }
};

inline void make_input(Planes& out,unsigned depth)
{
    out.allocate();
    auto to=out.luma.begin();
    for (unsigned y=0;y<height;++y)
        for (unsigned x=0;x<width;++x) *to++=static_cast<std::uint16_t>(input_luma(x,y,depth));
    to=out.chroma.begin();
    for (unsigned row=0;row<chroma_height;++row)
        for (unsigned x=0;x<chroma_width;++x)
            for (unsigned c=0;c<2;++c) *to++=static_cast<std::uint16_t>(input_chroma(x,row,c,depth));
}

// ---------------------------------------------------------------------------
// Memory layout of NV12 (8 bits) and P010 (10 bits in the high part, little
// endian): luma rows, then interleaved chroma rows with the same stride.

constexpr std::size_t sample_bytes(unsigned depth) { return depth==10 ? 2 : 1; }

inline std::vector<std::uint8_t> pack(const Planes& planes,unsigned depth)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve((planes.luma.size()+planes.chroma.size())*sample_bytes(depth));
    for (const auto plane : {&planes.luma,&planes.chroma})
        for (const unsigned code : *plane) {
            if (depth==10) bytes.push_back(static_cast<std::uint8_t>(code<<6));
            bytes.push_back(static_cast<std::uint8_t>(depth==10 ? code>>2 : code));
        }
    return bytes;
}

struct Layout {
    std::size_t stride=0;
    unsigned frame_width=0, frame_height=0; // Of the buffer, including padding.
    unsigned left=0, top=0;                 // Of the visible picture in it.
};

// Null, or a token. Accepts only a layout without any room for interpretation.
inline const char* unpack(const std::uint8_t* data,std::size_t size,const Layout& at,unsigned depth,
                          Planes& out)
{
    const auto step=sample_bytes(depth);
    if (!data || at.frame_width>8192 || at.frame_height>8192 || at.stride>65536 ||
        at.frame_width%2 || at.frame_height%2 || at.left%2 || at.top%2 ||
        at.frame_width<width || at.left>at.frame_width-width ||
        at.frame_height<height || at.top>at.frame_height-height)
        return "decoder_geometry";
    if (at.stride%step || at.stride<at.frame_width*step || size!=at.stride*at.frame_height/2*3)
        return "decoder_layout";
    out.allocate();
    unsigned padding=0; // The low bits of P010 must be zero. Otherwise it is not 10 bits.
    const auto rows=[&](std::size_t first,unsigned count,std::vector<std::uint16_t>& plane) {
        auto to=plane.begin();
        for (unsigned y=0;y<count;++y) {
            auto from=data+(first+y)*at.stride+at.left*step;
            for (unsigned x=0;x<width;++x,from+=step) {
                unsigned value=from[0];
                if (depth==10) {
                    value|=unsigned{from[1]}<<8;
                    padding|=value&63;
                    value>>=6;
                }
                *to++=static_cast<std::uint16_t>(value);
            }
        }
    };
    rows(at.top,height,out.luma);
    rows(std::size_t{at.frame_height}+at.top/2,chroma_height,out.chroma);
    return padding ? "decoder_padding" : nullptr;
}

// ---------------------------------------------------------------------------
// Differences of code values. Raw sums, so that nothing is lost by rounding.

struct Error {
    std::uint64_t count=0, different=0, absolute=0, squares=0;
    std::int64_t sum=0;     // Of actual minus reference.
    std::uint64_t clipped=0; // Reached a limit of the nominal range that the reference had not.
    unsigned maximum=0;
    std::array<std::uint32_t,1024> histogram{};

    constexpr void add(int reference,int actual,int low,int high) {
        const int delta=actual-reference;
        const auto size=static_cast<unsigned>(delta<0 ? -delta : delta);
        ++count;
        if (delta) ++different;
        sum+=delta;
        absolute+=size;
        squares+=std::uint64_t{size}*size;
        if ((actual<=low && reference>low) || (actual>=high && reference<high)) ++clipped;
        maximum=std::max(maximum,size);
        ++histogram[std::min<std::size_t>(size,histogram.size()-1)];
    }
    // The smallest difference that at least percent of all samples do not exceed.
    constexpr unsigned percentile(unsigned percent) const {
        const auto rank=(count*percent+99)/100;
        std::uint64_t seen=0;
        for (unsigned i=0;i<histogram.size();++i)
            if ((seen+=histogram[i])>=rank) return i;
        return maximum;
    }
};

// Each step is measured against its own reference. The first three are in
// 10-bit codes and need no encoder. The last one compares the decoded picture
// with the exact encoder input, in codes of that depth.
//   subsample   4:2:2 original -> 10-bit 4:2:0, chroma interpolated back
//   depth       10-bit 4:2:0 -> input depth, zero for P010
//   conversion  4:2:2 original -> input, both of the above
//   codec       input -> decoded
enum Stage : unsigned { subsample, depth_change, conversion, codec };
inline constexpr unsigned stage_count=4, component_count=3; // Y, Cb, Cr.

struct Report {
    std::array<std::array<std::array<Error,component_count>,region_count>,stage_count> errors{};
};

// Vertical interpolation of co-sited 4:2:0 chroma. value(row) is in 10-bit codes.
template <class Value> int upsample(unsigned y,Value&& value)
{
    const int here=value(y/2);
    return y%2 ? (here+value(std::min(y/2+1,chroma_height-1))+1)/2 : here;
}

// decoded may be null. Then the codec stage stays empty. Rows next to another
// band contain some of its chroma and count for the band they lie in.
inline void measure(const Planes& input,const Planes* decoded,unsigned depth,Report& report)
{
    const int scale=depth==10 ? 1 : 4, low=64/scale;
    for (unsigned y=0;y<height;++y) {
        const auto region=y/band_height;
        for (unsigned x=0;x<width;++x) {
            const auto at=std::size_t{y}*width+x;
            const int source=source_luma(x,y), coded=input.luma[at];
            report.errors[subsample][region][0].add(source,source,64,940);
            report.errors[depth_change][region][0].add(source,coded*scale,64,940);
            report.errors[conversion][region][0].add(source,coded*scale,64,940);
            if (decoded) report.errors[codec][region][0].add(coded,decoded->luma[at],low,940/scale);
        }
    }
    for (unsigned c=0;c<2;++c) {
        for (unsigned y=0;y<height;++y) {
            const auto region=y/band_height;
            for (unsigned x=0;x<chroma_width;++x) {
                const int source=source_chroma(x,y,c);
                const int fine=upsample(y,[&](unsigned row) { return input_chroma(x,row,c,10); });
                const int coarse=upsample(y,[&](unsigned row) {
                    return input.chroma[(std::size_t{row}*chroma_width+x)*2+c]*scale;
                });
                report.errors[subsample][region][1+c].add(source,fine,64,960);
                report.errors[conversion][region][1+c].add(source,coarse,64,960);
            }
        }
        for (unsigned row=0;row<chroma_height;++row) {
            const auto region=2*row/band_height;
            for (unsigned x=0;x<chroma_width;++x) {
                const auto at=(std::size_t{row}*chroma_width+x)*2+c;
                const int coded=input.chroma[at];
                report.errors[depth_change][region][1+c].add(input_chroma(x,row,c,10),coded*scale,64,960);
                if (decoded)
                    report.errors[codec][region][1+c].add(coded,decoded->chroma[at],low,960/scale);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Null if the Annex B packet is exactly one IDR picture of the expected format
// that can be decoded without anything outside of the packet.
inline const char* inspect_idr(const std::uint8_t* data,std::size_t size,unsigned depth)
{
    std::size_t at=0;
    while (at<size && !data[at]) ++at;
    if (at<2 || at>=size || data[at]!=1) return "sample_framing";
    ++at;
    bool vps=false, sps=false, pps=false, picture=false;
    for (;;) {
        const auto end=find_start_code(data,size,at);
        const auto length=end-at;
        if (length<2 || (data[at]&0x80) || !(data[at+1]&7)) return "sample_malformed";
        if ((data[at]&1) || (data[at+1]>>3)) return "sample_layer";
        const unsigned type=(data[at]>>1)&0x3f;
        if (type==32) vps=true;
        else if (type==33) {
            Sps set;
            if (parse_sps(data+at,length,set)!=SpsParse::ok) return "sample_sps_invalid";
            if (set.chroma!=1 || set.luma_depth!=depth || set.chroma_depth!=depth ||
                set.width!=width || set.height!=height)
                return "sample_format_mismatch";
            sps=true;
        } else if (type==34) pps=true;
        else if (type<32) {
            if (type!=19 && type!=20) return "sample_not_idr";
            if (length<3) return "sample_malformed";
            if (!vps || !sps || !pps) return "sample_parameter_sets_missing";
            // The flag marks the first slice of a picture. There must be one picture.
            if (((data[at+2]&0x80)!=0)==picture) return "sample_pictures";
            picture=true;
        }
        if (end==size) break;
        at=end+3;
    }
    return picture ? nullptr : "sample_pictures";
}

} // namespace fr41::pixel
