// AC-166. Synthetic patch, conversion, layouts, error counters and the check of
// the decoder sample. No picture is loaded or saved.
#include "../windows/pixel_metrics.hpp"
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while(0)

namespace {
using namespace fr41;
using namespace fr41::pixel;
using Bytes=std::vector<std::uint8_t>;

// Ends of the ramps, and the steps they are made of.
static_assert(source_luma(0,0)==64 && source_luma(15,0)==65 && source_luma(1919,0)==191);
static_assert(source_luma(0,240)==64 && source_luma(1919,240)==940);
static_assert(source_luma(0,480)==940 && source_luma(64,480)<940 && source_luma(1919,480)==940);
static_assert(source_luma(0,960)==64 && source_luma(1919,1199)==940);

// Cell edges at an odd and at an even column. Chroma sits on even pixels.
static_assert(source_chroma(29,720,0)==palette[0].cb);
static_assert(source_chroma(30,720,0)==(3*palette[0].cb+palette[1].cb+2)/4);
static_assert(source_chroma(31,720,0)==palette[1].cb);
static_assert(source_chroma(61,720,1)==(palette[1].cr+3*palette[2].cr+2)/4);
// The same for rows, where 4:2:0 loses resolution.
static_assert(input_chroma(10,375,0,10)==(3*palette[0].cb+palette[1].cb+2)/4);
static_assert(input_chroma(10,391,1,10)==(palette[1].cr+3*palette[2].cr+2)/4);
static_assert(input_chroma(10,375,0,8)==(3*palette[0].cb+palette[1].cb+8)/16);
static_assert(input_chroma(0,0,0,10)==512 && input_chroma(0,0,0,8)==128);

struct Writer {
    Bytes bytes;
    unsigned used=0;
    void put(std::uint64_t value,unsigned count) {
        while (count--) {
            if (!used) bytes.push_back(0);
            bytes.back()=static_cast<std::uint8_t>(bytes.back()|(((value>>count)&1u)<<(7-used)));
            used=(used+1)%8;
        }
    }
    void ue(std::uint32_t value) {
        const auto code=std::uint64_t{value}+1;
        unsigned length=0;
        while (code>>length) ++length;
        put(0,length-1);
        put(code,length);
    }
};

// The shortest valid SPS.
Bytes make_sps(unsigned depth,unsigned chroma=1,unsigned rows=height)
{
    Writer w;
    w.put(0,4); w.put(0,3); w.put(1,1);
    w.put(depth==8 ? 1 : 2,8); w.put(0x20000000,32); w.put(0,48); w.put(123,8);
    w.ue(0); w.ue(chroma); w.ue(width); w.ue(rows); w.put(0,1);
    w.ue(depth-8); w.ue(depth-8);
    w.ue(4); w.put(1,1); w.ue(4); w.ue(0); w.ue(0);
    for (unsigned value : {0u,3u,0u,3u,0u,0u}) w.ue(value);
    w.put(0,1); w.put(3,2); w.put(0,1); w.ue(0); w.put(0,1); w.put(3,2);
    w.put(0,1); w.put(0,1); w.put(1,1);
    Bytes nal{0x42,0x01};
    unsigned zeros=0;
    for (auto byte : w.bytes) {
        if (zeros>=2 && byte<=3) { nal.push_back(3); zeros=0; }
        nal.push_back(byte);
        zeros=byte ? 0 : zeros+1;
    }
    return nal;
}

Bytes packet(std::initializer_list<Bytes> nals)
{
    Bytes out{0};
    for (const auto& nal : nals) {
        out.insert(out.end(),{0,0,1});
        out.insert(out.end(),nal.begin(),nal.end());
    }
    return out;
}
bool is(const char* a,const char* b) { return a && !std::strcmp(a,b); }
const char* inspect(const Bytes& bytes,unsigned depth=10) { return inspect_idr(bytes.data(),bytes.size(),depth); }
} // namespace

int main()
{
    // The original stays in the nominal range and has the promised features.
    for (unsigned y=0;y<height;++y)
        for (unsigned x=0;x<width;++x) {
            const int code=source_luma(x,y);
            CHECK(code>=64 && code<=940);
            if (y/band_height==stair) CHECK(code%4==0);
            if (x && y/band_height<=gray) {
                const int step=code-source_luma(x-1,y);
                CHECK(step==0 || step==1);
            }
            if (x%2) continue;
            for (unsigned c=0;c<2;++c) {
                const int chroma=source_chroma(x/2,y,c);
                CHECK(chroma>=64 && chroma<=960);
                if (y/band_height!=color) CHECK(chroma==512);
            }
        }

    for (unsigned depth : {8u,10u}) {
        Planes input;
        make_input(input,depth);
        CHECK(input.luma.size()==1920u*1200u && input.chroma.size()==1920u*600u);
        CHECK(input.luma[1919]==(depth==8 ? 48 : 191) && input.chroma[0]==(depth==8 ? 128 : 512));
        CHECK(input.chroma[(375u*960u+10u)*2]==input_chroma(10,375,0,depth));

        // Layouts, tight and with padding on all sides.
        const auto step=sample_bytes(depth);
        const auto bytes=pack(input,depth);
        CHECK(bytes.size()==1920u*1800u*step);
        if (depth==10) CHECK(bytes[0]==0 && bytes[1]==16); // 64<<6, little endian.
        else CHECK(bytes[0]==16);
        Planes back;
        const Layout tight{1920*step,1920,1200,0,0};
        CHECK(!unpack(bytes.data(),bytes.size(),tight,depth,back));
        CHECK(back.luma==input.luma && back.chroma==input.chroma);

        const Layout padded{2048*step,1984,1216,32,8};
        Bytes frame(padded.stride*1824);
        for (std::size_t y=0;y<1800;++y) {
            const auto row=y<1200 ? 8+y : 1216+4+(y-1200);
            std::memcpy(frame.data()+row*padded.stride+32*step,bytes.data()+y*1920*step,1920*step);
        }
        back={};
        CHECK(!unpack(frame.data(),frame.size(),padded,depth,back));
        CHECK(back.luma==input.luma && back.chroma==input.chroma);

        CHECK(is(unpack(frame.data(),frame.size()-1,padded,depth,back),"decoder_layout"));
        auto wrong=padded;
        wrong.stride=1920*step; // Less than one row of the frame.
        CHECK(is(unpack(frame.data(),frame.size(),wrong,depth,back),"decoder_layout"));
        wrong=padded; wrong.left=33;
        CHECK(is(unpack(frame.data(),frame.size(),wrong,depth,back),"decoder_geometry"));
        wrong=padded; wrong.left=66;
        CHECK(is(unpack(frame.data(),frame.size(),wrong,depth,back),"decoder_geometry"));
        wrong=padded; wrong.top=18;
        CHECK(is(unpack(frame.data(),frame.size(),wrong,depth,back),"decoder_geometry"));
        wrong=tight; wrong.frame_height=1080;
        CHECK(is(unpack(bytes.data(),bytes.size(),wrong,depth,back),"decoder_geometry"));
        CHECK(is(unpack(nullptr,bytes.size(),tight,depth,back),"decoder_geometry"));
        if (depth==10) { // More than 10 bits must not pass as P010.
            auto deep=bytes;
            deep[100]|=1;
            CHECK(is(unpack(deep.data(),deep.size(),tight,depth,back),"decoder_padding"));
        }

        // A perfect decoder. What is left belongs to the conversion alone.
        auto report=std::make_unique<Report>();
        measure(input,&input,depth,*report);
        const auto& e=report->errors;
        for (unsigned region=0;region<region_count;++region)
            for (unsigned c=0;c<component_count;++c) {
                const std::uint64_t full=c ? 960u*240u : 1920u*240u;
                const std::uint64_t coded=c ? 960u*120u : 1920u*240u;
                CHECK(e[subsample][region][c].count==full && e[conversion][region][c].count==full);
                CHECK(e[depth_change][region][c].count==coded && e[codec][region][c].count==coded);
                CHECK(!e[codec][region][c].different && !e[codec][region][c].clipped);
                CHECK(e[depth_change][region][c].maximum<=(depth==8 ? 3u : 0u));
                if (!c) CHECK(!e[subsample][region][c].different);
            }
        CHECK(!e[subsample][dark][1].different && !e[subsample][gray][2].different);
        CHECK(e[subsample][color][1].different && e[subsample][color][2].different);
        CHECK(!e[depth_change][stair][0].different); // Existing steps are no new error.
        CHECK((e[depth_change][dark][0].different!=0)==(depth==8));
        CHECK(e[depth_change][gray][0].maximum==(depth==8 ? 2u : 0u));
        if (depth==10) CHECK(e[conversion][color][1].squares==e[subsample][color][1].squares);

        // Coding errors are counted where they are, and nowhere else.
        auto decoded=input;
        decoded.luma[0]=static_cast<std::uint16_t>(decoded.luma[0]+5);
        decoded.luma[1920u*300u+960u]=static_cast<std::uint16_t>(depth==8 ? 235 : 940);
        const auto cr=(500u*960u+7u)*2+1; // Row 1000 of the picture.
        decoded.chroma[cr]=static_cast<std::uint16_t>(decoded.chroma[cr]-3);
        auto changed=std::make_unique<Report>();
        measure(input,&decoded,depth,*changed);
        const auto& d=changed->errors;
        CHECK(d[codec][dark][0].different==1 && d[codec][dark][0].sum==5 && d[codec][dark][0].squares==25);
        CHECK(d[codec][dark][0].maximum==5 && d[codec][dark][0].percentile(99)==0 && !d[codec][dark][0].clipped);
        CHECK(d[codec][gray][0].different==1 && d[codec][gray][0].clipped==1);
        CHECK(d[codec][stair][2].different==1 && d[codec][stair][2].sum==-3 && d[codec][stair][2].absolute==3);
        CHECK(!d[codec][stair][1].different && !d[codec][color][0].different);
        for (unsigned stage : {0u,1u,2u})
            for (unsigned region=0;region<region_count;++region)
                for (unsigned c=0;c<component_count;++c)
                    CHECK(d[stage][region][c].squares==e[stage][region][c].squares);

        // Without a decoder the conversion is still known.
        auto alone=std::make_unique<Report>();
        measure(input,nullptr,depth,*alone);
        CHECK(!alone->errors[codec][dark][0].count);
        CHECK(alone->errors[conversion][color][1].squares==e[conversion][color][1].squares);
    }

    // Counters.
    {
        Error e;
        CHECK(e.percentile(99)==0);
        for (int i=0;i<98;++i) e.add(500,500,64,940);
        e.add(500,497,64,940);
        CHECK(e.percentile(98)==0 && e.percentile(99)==3 && e.percentile(100)==3); // Rounded up.
        e.add(500,507,64,940);
        CHECK(e.count==100 && e.different==2 && e.sum==4 && e.absolute==10 && e.squares==58);
        CHECK(e.percentile(98)==0 && e.percentile(99)==3 && e.percentile(100)==7 && e.maximum==7);
        e.add(64,60,64,940); // Was at the limit before.
        e.add(940,940,64,940);
        CHECK(!e.clipped);
        e.add(65,64,64,940);
        e.add(939,1023,64,940);
        CHECK(e.clipped==2);
    }

    // The sample must be one self-contained IDR picture.
    {
        const Bytes vps{0x40,1,0x0c}, pps{0x44,1,0xc1}, aud{0x46,1,0x50};
        const Bytes first{0x26,1,0xaf,0x11}, more{0x26,1,0x2f,0x11}, idr_n{0x28,1,0xaf};
        const Bytes trail{0x02,1,0xd0}, cra{0x2a,1,0xaf}, suffix{0x50,1,0x80};
        for (unsigned depth : {8u,10u}) {
            const auto sps=make_sps(depth);
            Sps parsed;
            CHECK(parse_sps(sps.data(),sps.size(),parsed)==SpsParse::ok);
            CHECK(!inspect(packet({aud,vps,sps,pps,first,more,suffix}),depth));
            CHECK(!inspect(packet({vps,sps,pps,idr_n}),depth));
            CHECK(is(inspect(packet({vps,sps,pps,first}),18-depth),"sample_format_mismatch"));
        }
        const auto sps=make_sps(10);
        CHECK(is(inspect(packet({vps,make_sps(10,2),pps,first})),"sample_format_mismatch"));
        CHECK(is(inspect(packet({vps,make_sps(10,1,1080),pps,first})),"sample_format_mismatch"));
        CHECK(is(inspect(packet({vps,{0x42,1,1},pps,first})),"sample_sps_invalid"));
        CHECK(is(inspect(packet({sps,pps,first})),"sample_parameter_sets_missing"));
        CHECK(is(inspect(packet({vps,pps,first})),"sample_parameter_sets_missing"));
        CHECK(is(inspect(packet({vps,sps,first,pps})),"sample_parameter_sets_missing"));
        CHECK(is(inspect(packet({vps,sps,pps,trail})),"sample_not_idr"));
        CHECK(is(inspect(packet({vps,sps,pps,cra})),"sample_not_idr"));
        CHECK(is(inspect(packet({vps,sps,pps,first,trail})),"sample_not_idr"));
        CHECK(is(inspect(packet({vps,sps,pps,first,first})),"sample_pictures"));
        CHECK(is(inspect(packet({vps,sps,pps,more})),"sample_pictures"));
        CHECK(is(inspect(packet({vps,sps,pps})),"sample_pictures"));
        CHECK(is(inspect(packet({{0x40,9,0x0c},sps,pps,first})),"sample_layer"));
        CHECK(is(inspect(packet({{0x40,0,0x0c},sps,pps,first})),"sample_malformed"));
        CHECK(is(inspect(packet({vps,sps,pps,{0x26,1}})),"sample_malformed"));
        CHECK(is(inspect(packet({vps,sps,pps,first,{}})),"sample_malformed"));
        CHECK(is(inspect({}),"sample_framing") && is(inspect({0,0,0}),"sample_framing"));
        CHECK(is(inspect({0,0,0,40,0x26,1,0xaf}),"sample_framing")); // Length prefixed.
    }
    return 0;
}
