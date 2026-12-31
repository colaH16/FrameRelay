// AC-162. Synthetic parameter sets against the parser that the encoder uses.
#include "../windows/compression_sps.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while(0)

namespace {
using namespace fr41;
using Bytes=std::vector<std::uint8_t>;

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

struct Fixture {
    unsigned layers=0;
    std::uint32_t profile=2, compatible=0x20000000, chroma=1, luma=10, chroma_depth=10;
    std::uint32_t width=1920, height=1200, crop_bottom=0;
    bool vui=true, signal=true, described=true, full=false;
    std::uint32_t primaries=9, transfer=16, matrix=9;
    bool rich=false;      // Every optional syntax element that has a length.
    bool range_extension=false, multilayer_extension=false;
    unsigned other_extensions=0; // The six flags after these two.
    bool stop=true;
};

Bytes build(const Fixture& f)
{
    Writer w;
    w.put(0,4); w.put(f.layers,3); w.put(1,1);
    w.put(0,3); w.put(f.profile,5); w.put(f.compatible,32); w.put(0,48); w.put(123,8);
    for (unsigned i=0;i<f.layers;++i) w.put(3,2);
    if (f.layers) w.put(0,2*(8-f.layers));
    for (unsigned i=0;i<f.layers;++i) { w.put(0,64); w.put(0,24); w.put(120,8); }

    w.ue(0); w.ue(f.chroma);
    if (f.chroma==3) w.put(0,1);
    w.ue(f.width); w.ue(f.height);
    w.put(f.crop_bottom!=0,1);
    if (f.crop_bottom) { w.ue(0); w.ue(0); w.ue(0); w.ue(f.crop_bottom); }
    w.ue(f.luma-8); w.ue(f.chroma_depth-8);

    w.ue(4); // 8 bit picture order count.
    w.put(1,1);
    for (unsigned i=0;i<=f.layers;++i) { w.ue(4); w.ue(0); w.ue(0); }
    for (unsigned value : {0u,3u,0u,3u,0u,0u}) w.ue(value);
    w.put(f.rich,1);
    if (f.rich) {
        w.put(1,1);
        for (unsigned size=0;size<4;++size)
            for (unsigned matrix=0;matrix<6;matrix+=size==3 ? 3 : 1) {
                const bool coded=!matrix && size!=1;
                w.put(coded,1);
                if (!coded) { w.ue(0); continue; }
                if (size>1) w.ue(8);
                for (unsigned i=0;i<(size ? 64u : 16u);++i) w.ue(i%3);
            }
    }
    w.put(3,2);
    w.put(f.rich,1);
    if (f.rich) { w.put(0x77,8); w.ue(0); w.ue(2); w.put(1,1); }
    if (f.rich) {
        w.ue(3);
        w.ue(1); w.ue(0); w.ue(0); w.put(1,1);                // {-1}
        w.put(1,1); w.put(1,1); w.ue(0); w.put(3,2);          // {-1,-2}
        w.put(1,1); w.put(0,1); w.ue(1); w.put(1,1);          // Shift +2: {+1}, a zero delta
        w.put(1,1); w.put(0,2);                               // and one unused.
        w.put(1,1); w.ue(2); w.put(5,8); w.put(1,1); w.put(6,8); w.put(0,1);
    } else {
        w.ue(1); w.ue(1); w.ue(0); w.ue(0); w.put(1,1);
        w.put(0,1);
    }
    w.put(3,2);

    w.put(f.vui,1);
    if (f.vui) {
        w.put(f.rich,1);
        if (f.rich) { w.put(255,8); w.put(1,16); w.put(1,16); }
        w.put(f.rich,1);
        if (f.rich) w.put(0,1);
        w.put(f.signal,1);
        if (f.signal) {
            w.put(5,3); w.put(f.full,1); w.put(f.described,1);
            if (f.described) { w.put(f.primaries,8); w.put(f.transfer,8); w.put(f.matrix,8); }
        }
        w.put(f.rich,1);
        if (f.rich) { w.ue(2); w.ue(2); }
        w.put(0,3);
        w.put(f.rich,1);
        if (f.rich) for (int i=0;i<4;++i) w.ue(0);
        w.put(1,1); w.put(1,32); w.put(60,32); w.put(0,1);
        w.put(f.rich,1);
        if (f.rich) {
            w.put(3,2); w.put(1,1); w.put(0,19); w.put(0,8); w.put(0,4); w.put(0,15);
            for (unsigned i=0;i<=f.layers;++i) {
                w.put(0,1); w.put(0,1); w.put(0,1); w.ue(1); // Two buffers.
                for (int j=0;j<4;++j) { w.ue(1000); w.ue(2000); w.ue(3); w.ue(4); w.put(1,1); }
            }
        }
        w.put(1,1); w.put(3,3); w.ue(0); w.ue(2); w.ue(1); w.ue(15); w.ue(15);
    }
    const bool extended=f.range_extension || f.multilayer_extension || f.other_extensions;
    w.put(extended,1);
    if (extended) {
        w.put(f.range_extension,1); w.put(f.multilayer_extension,1); w.put(f.other_extensions,6);
        if (f.range_extension) w.put(0,9);
        if (f.multilayer_extension) w.put(0,1);
    }
    if (f.stop) w.put(1,1);

    Bytes nal{0x42,0x01};
    unsigned zeros=0;
    for (auto byte : w.bytes) {
        if (zeros>=2 && byte<=3) { nal.push_back(3); zeros=0; }
        nal.push_back(byte);
        zeros=byte ? 0 : zeros+1;
    }
    return nal;
}

SpsExpect main10() { return {2,false,1,10,1920,1200,true}; }

const char* verdict(const Fixture& f,const SpsExpect& want=main10(),bool negotiated=true)
{
    const auto nal=build(f);
    SpsSignal signal;
    signal.reset(want,nullptr,0);
    signal.negotiated(negotiated);
    const auto token=signal.add(SpsSource::stream,nal.data(),nal.size());
    if (signal.verified()!=!token) return "inconsistent";
    return token ? token : "ok";
}
bool is(const char* a,const char* b) { return !std::strcmp(a,b); }

void append(Bytes& to,const Bytes& nal,bool four)
{
    if (four) to.push_back(0);
    to.insert(to.end(),{0,0,1});
    to.insert(to.end(),nal.begin(),nal.end());
}
} // namespace

int main()
{
    // Values, and the optional syntax before and after them.
    for (unsigned layers : {0u,2u,6u})
        for (bool rich : {false,true})
            for (bool extension : {false,true}) {
                Fixture f;
                f.layers=layers; f.rich=rich; f.range_extension=extension;
                const auto nal=build(f);
                Sps s;
                CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::ok);
                CHECK(s.stage==SpsStage::complete && s.profile==2 && s.compatible==0x20000000);
                CHECK(s.chroma==1 && s.width==1920 && s.height==1200 && s.luma_depth==10 && s.chroma_depth==10);
                CHECK(s.vui && s.signal && s.described && !s.full_range);
                CHECK(s.primaries==9 && s.transfer==16 && s.matrix==9);
                CHECK(is(verdict(f),"ok"));
                // No shorter prefix may pass, wherever it was cut.
                for (std::size_t size=0;size<nal.size();++size)
                    CHECK(parse_sps(nal.data(),size,s)==SpsParse::truncated && s.stage!=SpsStage::complete);
            }

    // Zero bytes before the next start code are not part of the set.
    {
        auto nal=build({});
        nal.insert(nal.end(),{0,0,0});
        Sps s;
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::ok);
        nal.insert(nal.end(),{0x55});
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::invalid);
        nal=build({});
        nal.push_back(0x55);
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::invalid);
        nal=build({});
        nal[1]=0x09; // Another layer.
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::invalid);
        Fixture unstopped;
        unstopped.stop=false;
        nal=build(unstopped);
        CHECK(parse_sps(nal.data(),nal.size(),s)!=SpsParse::ok);
    }

    // An escape must protect a byte of 0 to 3. Anything else is not HEVC.
    {
        const auto good=build({});
        const Bytes escape{0,0,3};
        const auto at=static_cast<std::size_t>(
            std::search(good.begin(),good.end(),escape.begin(),escape.end())-good.begin());
        CHECK(at+3<good.size() && good[at+3]<=3);
        Sps s;
        for (unsigned value : {4u,5u,0x80u,0xffu}) {
            auto nal=good;
            nal[at+3]=static_cast<std::uint8_t>(value);
            CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::invalid);
            nal=good; // Also behind a set that is otherwise complete.
            nal.insert(nal.end(),{0,0,3,static_cast<std::uint8_t>(value)});
            CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::invalid);
        }
        auto nal=good;
        nal.insert(nal.end(),{0,0,3});
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::truncated);
        nal.insert(nal.end(),{0,0}); // Trailing zeros do not complete it.
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::truncated);
        SpsSignal signal;
        signal.reset(main10(),nullptr,0);
        CHECK(is(signal.add(SpsSource::stream,nal.data(),nal.size()),"sps_truncated") && !signal.verified());
    }

    // Extensions of known length are read. Others hide the rest of the set.
    {
        Fixture x;
        x.multilayer_extension=true;
        CHECK(is(verdict(x),"ok"));
        x.range_extension=true;
        CHECK(is(verdict(x),"ok"));
        for (bool range : {false,true})
            for (unsigned bit=0;bit<6;++bit) {
                x={};
                x.range_extension=range;
                x.other_extensions=1u<<bit;
                const auto nal=build(x);
                Sps s;
                CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::unsupported);
                CHECK(s.stage==SpsStage::color && s.primaries==9);
                CHECK(is(verdict(x),"sps_extension_unsupported"));
            }
        x={}; // The bits after a range extension are still checked.
        x.range_extension=true;
        x.stop=false;
        const auto nal=build(x);
        Sps s;
        CHECK(parse_sps(nal.data(),nal.size(),s)!=SpsParse::ok);
    }

    // Absent, explicitly unspecified, reserved and wrong are different findings.
    Fixture f;
    f.vui=false;
    CHECK(is(verdict(f),"sps_color_missing"));
    f={}; f.signal=false;
    CHECK(is(verdict(f),"sps_color_missing"));
    f={}; f.described=false;
    CHECK(is(verdict(f),"sps_color_missing"));
    {
        const auto nal=build(f);
        Sps s;
        CHECK(parse_sps(nal.data(),nal.size(),s)==SpsParse::ok);
        CHECK(s.vui && s.signal && !s.described && s.primaries==2);
        const auto color=check_color(s,true);
        CHECK(color.range==ColorField::match && color.primaries==ColorField::missing);
    }
    for (int field=0;field<3;++field) {
        const auto with=[&](std::uint32_t value) {
            Fixture x;
            (field==0 ? x.primaries : field==1 ? x.transfer : x.matrix)=value;
            return verdict(x);
        };
        CHECK(is(with(2),"sps_color_unspecified"));
        CHECK(is(with(3),"sps_color_invalid"));
        CHECK(is(with(255),"sps_color_invalid"));
        CHECK(is(with(1),"sps_color_mismatch"));
    }
    f={}; f.primaries=1; f.transfer=2; // A contradiction outranks a gap.
    CHECK(is(verdict(f),"sps_color_mismatch"));
    f={}; f.transfer=18;
    CHECK(is(verdict(f),"sps_color_mismatch"));
    f={}; f.matrix=10;
    CHECK(is(verdict(f),"sps_color_mismatch"));
    f={}; f.full=true;
    CHECK(is(verdict(f),"sps_color_mismatch"));
    f={}; f.full=true; f.described=false;
    CHECK(is(verdict(f),"sps_color_mismatch"));

    // Geometry.
    f={}; f.height=1208; f.crop_bottom=4;
    CHECK(is(verdict(f),"ok"));
    f.crop_bottom=3;
    CHECK(is(verdict(f),"sps_size_mismatch"));
    f.crop_bottom=604;
    CHECK(is(verdict(f),"sps_malformed"));
    f={}; f.chroma=2;
    CHECK(is(verdict(f),"sps_chroma_mismatch"));
    f={}; f.chroma_depth=8;
    CHECK(is(verdict(f),"sps_depth_mismatch"));

    // D-287. 8 and 10 bits never stand in for each other. A Main stream also
    // claims Main 10 compatibility, so the depth must decide.
    Fixture eight;
    eight.profile=1; eight.compatible=0x60000000; eight.luma=eight.chroma_depth=8;
    const SpsExpect main8{1,true,1,8,1920,1200,true};
    CHECK(is(verdict(eight,main8),"ok"));
    CHECK(is(verdict(eight),"sps_depth_mismatch"));
    CHECK(is(verdict({},main8),"sps_profile_mismatch"));
    f=eight; f.profile=2;
    CHECK(is(verdict(f,main8),"sps_profile_mismatch"));
    f=eight; f.luma=10;
    CHECK(is(verdict(f,main8),"sps_depth_mismatch"));
    f=eight; f.described=false;
    CHECK(is(verdict(f,main8),"sps_color_missing"));

    // 4:2:2.
    Fixture rext;
    rext.profile=4; rext.compatible=0x08000000; rext.chroma=2; rext.range_extension=true;
    const SpsExpect main422{4,false,2,10,1920,1200,true};
    CHECK(is(verdict(rext,main422),"ok"));
    CHECK(is(verdict(rext),"sps_profile_mismatch"));
    CHECK(is(verdict({},main422),"sps_profile_mismatch"));

    // SDR keeps its fallback to the negotiated type, but not against evidence.
    auto sdr=main10();
    sdr.hdr=false;
    f={}; f.primaries=f.transfer=f.matrix=1;
    CHECK(is(verdict(f,sdr,false),"ok"));
    f.transfer=6;
    CHECK(is(verdict(f,sdr,false),"ok"));
    f.transfer=2;
    CHECK(is(verdict(f,sdr,true),"ok") && is(verdict(f,sdr,false),"color_unverified"));
    f.vui=false;
    CHECK(is(verdict(f,sdr,true),"ok") && is(verdict(f,sdr,false),"color_unverified"));
    CHECK(is(verdict({},sdr),"sps_color_mismatch"));

    // Repetition, change, conflict between sources, and the log.
    {
        const auto good=build({});
        Fixture other;
        other.primaries=other.transfer=other.matrix=1;
        const auto wrong=build(other);
        SpsLog log;
        SpsSignal signal;
        signal.reset(main10(),&log,3);
        CHECK(!signal.verified() && !signal.seen(SpsSource::stream));
        for (int i=0;i<5;++i) CHECK(!signal.add(SpsSource::stream,good.data(),good.size()));
        CHECK(!signal.add(SpsSource::header,good.data(),good.size()));
        CHECK(!signal.add(SpsSource::stream,good.data(),good.size()));
        CHECK(log.size==2 && log.records[0].count==6 && log.records[1].count==1 && log.records[0].attempt==3);
        CHECK(signal.verified() && signal.seen(SpsSource::header));
        signal.renew();
        CHECK(!signal.verified());
        CHECK(is(signal.add(SpsSource::stream,wrong.data(),wrong.size()),"sps_signal_changed"));
        // The first failure is final.
        CHECK(is(signal.add(SpsSource::stream,good.data(),good.size()),"sps_signal_changed"));
        CHECK(!signal.verified() && log.size==4 && log.records[2].sps.primaries==1);

        signal.reset(main10(),nullptr,0);
        CHECK(!signal.add(SpsSource::stream,good.data(),good.size()));
        CHECK(is(signal.add(SpsSource::header,wrong.data(),wrong.size()),"sps_source_conflict"));

        // A gap in one source is a gap, not a conflict.
        other={}; other.described=false;
        const auto silent=build(other);
        signal.reset(main10(),nullptr,0);
        CHECK(!signal.add(SpsSource::header,good.data(),good.size()));
        CHECK(is(signal.add(SpsSource::stream,silent.data(),silent.size()),"sps_color_missing"));

        // SDR may only change the name of the curve.
        other={}; other.primaries=other.transfer=other.matrix=1;
        const auto first=build(other);
        other.transfer=6;
        const auto renamed=build(other);
        other.transfer=2;
        const auto lost=build(other);
        signal.reset(sdr,nullptr,0);
        signal.negotiated(true);
        CHECK(!signal.add(SpsSource::stream,first.data(),first.size()));
        CHECK(!signal.add(SpsSource::stream,renamed.data(),renamed.size()));
        CHECK(!signal.add(SpsSource::header,lost.data(),lost.size()));
        CHECK(is(signal.add(SpsSource::stream,lost.data(),lost.size()),"sps_signal_changed"));

        SpsLog full;
        for (int i=0;i<20;++i) {
            SpsRecord record;
            record.sps.width=static_cast<std::uint64_t>(i);
            full.add(record);
        }
        CHECK(full.size==16 && full.dropped==4);
    }

    // Packets.
    {
        const auto sps=build({});
        const Bytes vps{0x40,0x01,0x0c}, idr{0x26,0x01,0x80,0x11}, trail{0x02,0x01,0x80};
        bool picture=false, key=false;
        unsigned sets=0;
        const auto scan=[&](const Bytes& data,bool pass=true) {
            picture=key=false;
            sets=0;
            return scan_nals(data.data(),data.size(),picture,key,[&](const std::uint8_t* nal,std::size_t size) {
                Sps s;
                ++sets;
                return pass && parse_sps(nal,size,s)==SpsParse::ok;
            });
        };
        for (bool four : {false,true}) {
            Bytes packet;
            append(packet,vps,true); append(packet,sps,four); append(packet,idr,four);
            CHECK(scan(packet)==NalScan::ok && picture && key && sets==1);
            CHECK(scan(packet,false)==NalScan::rejected && !picture);
            packet.clear();
            append(packet,trail,four);
            CHECK(scan(packet)==NalScan::ok && picture && !key && !sets);
            packet.clear(); // A sequence header has no picture.
            append(packet,vps,four); append(packet,sps,four);
            CHECK(scan(packet)==NalScan::ok && !picture && sets==1);
            packet.resize(packet.size()-1);
            CHECK(scan(packet)==NalScan::rejected);
        }
        CHECK(scan({})==NalScan::framing && scan({0,0})==NalScan::framing);
        CHECK(scan({0,0,0,40,0x42,1})==NalScan::framing); // Length prefixed.
        CHECK(scan({0,0,1,0x42})==NalScan::malformed);
        CHECK(scan({0,0,1,0xc2,1,1})==NalScan::malformed);
        CHECK(scan({0,0,1,0x40,0,0,1,0x26,1,0x80})==NalScan::malformed);
    }
    return 0;
}
