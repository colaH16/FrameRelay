// AC-165. One fixed candidate, its identity, and every parameter set it sends.
#include "../windows/compression_candidate.hpp"
#include "../windows/compression_sps.hpp"
#include <cstdio>
#include <cstring>
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while(0)

namespace {
using namespace fr41;
using Bytes=std::vector<std::uint8_t>;

CandidateFacts entry(int component,const wchar_t* url)
{
    CandidateFacts facts;
    facts.present=true;
    if (component>=0) {
        facts.component.emplace();
        facts.component->fill(static_cast<std::uint8_t>(component));
    }
    if (url) facts.url=url;
    return facts;
}

bool is(const char* a,const char* b) { return a && !std::strcmp(a,b); }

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

// A 1920x1200 4:2:0 set without optional parts.
Bytes set(unsigned depth,bool described,bool full=false,unsigned transfer=16)
{
    Writer w;
    w.put(1,8); // One temporal layer, nested.
    w.put(depth==8 ? 1 : 2,8); w.put(depth==8 ? 0x60000000 : 0x20000000,32); w.put(0,48); w.put(123,8);
    w.ue(0); w.ue(1); w.ue(1920); w.ue(1200); w.put(0,1);
    w.ue(depth-8); w.ue(depth-8);
    w.ue(4); w.put(1,1); w.ue(4); w.ue(0); w.ue(0);
    for (unsigned value : {0u,3u,0u,3u,0u,0u}) w.ue(value);
    w.put(0,1); w.put(0,2); w.put(0,1); w.ue(0); w.put(0,1); w.put(3,2);
    w.put(1,1); w.put(0,2); w.put(1,1); // VUI with a video signal type.
    w.put(5,3); w.put(full,1); w.put(described,1);
    if (described) { w.put(9,8); w.put(transfer,8); w.put(9,8); }
    w.put(0,7);
    w.put(0,1); w.put(1,1);

    Bytes nal{0x42,0x01};
    unsigned zeros=0;
    for (auto byte : w.bytes) {
        if (zeros>=2 && byte<=3) { nal.push_back(3); zeros=0; }
        nal.push_back(byte);
        zeros=byte ? 0 : zeros+1;
    }
    return nal;
}

Bytes join(std::initializer_list<Bytes> nals)
{
    Bytes packet;
    for (const auto& nal : nals) {
        packet.insert(packet.end(),{0,0,0,1});
        packet.insert(packet.end(),nal.begin(),nal.end());
    }
    return packet;
}

// Feeds a packet the way the encoder does.
struct Stream {
    SpsSignal signal;
    NalCounts counts;
    bool picture=false, key=false;
    Stream(unsigned depth,SpsLog* log,int attempt) {
        signal.reset({depth==8 ? 1u : 2u,depth==8,1,depth,1920,1200,true},log,attempt);
        signal.negotiated(true); // Must never count as evidence for HDR.
    }
    const char* add(const Bytes& packet) {
        const char* error=nullptr;
        picture=key=false;
        counts={};
        const auto result=scan_nals(packet.data(),packet.size(),picture,key,
            [&](const std::uint8_t* nal,std::size_t size) {
                error=signal.add(SpsSource::stream,nal,size);
                return !error;
            },&counts);
        return result==NalScan::ok || result==NalScan::rejected ? error : "framing";
    }
};
} // namespace

int main()
{
    // The request.
    CHECK(!check_candidate_request(kNoCandidate,false,false));
    CHECK(!check_candidate_request(0,true,true) && !check_candidate_request(31,true,true));
    CHECK(is(check_candidate_request(32,true,true),"candidate_invalid"));
    CHECK(is(check_candidate_request(-2,true,true),"candidate_invalid"));
    CHECK(is(check_candidate_request(0,false,true),"candidate_requires_hdr_420"));
    CHECK(is(check_candidate_request(0,true,false),"candidate_requires_hdr_420"));

    // A fixed candidate never has a successor. Automatic selection keeps all.
    for (int candidate=0;candidate<=kMaxCandidate;++candidate) {
        unsigned allowed=0;
        for (std::size_t i=0;i<40;++i) allowed+=candidate_allows(candidate,i);
        CHECK(allowed==1 && candidate_allows(candidate,static_cast<std::size_t>(candidate)));
    }
    CHECK(candidate_allows(kNoCandidate,0) && candidate_allows(kNoCandidate,39));
    CHECK(!candidate_allows(-2,0));

    // Identity.
    const auto a=entry(1,L"x"), b=entry(2,L"x"), c=entry(1,L"y");
    CHECK(same_entry(&a,a) && !same_entry(&a,c) && !same_entry(nullptr,a));
    CHECK(!same_entry(&a,entry(1,nullptr)) && !same_entry(&a,entry(-1,L"x")));
    CHECK(relate(a,a).overall==Relation::same);
    CHECK(relate(a,b).overall==Relation::different && relate(a,b).url==Relation::same);
    CHECK(relate(a,c).overall==Relation::different && relate(a,c).component==Relation::same);
    CHECK(relate(entry(1,nullptr),a).overall==Relation::unknown);
    CHECK(relate(entry(-1,L"x"),a).overall==Relation::unknown);
    CHECK(relate(entry(-1,nullptr),entry(-1,nullptr)).overall==Relation::unknown);
    CHECK(relate(entry(2,nullptr),a).overall==Relation::different);
    CHECK(relate({},a).overall==Relation::different && relate({},{}).overall==Relation::unknown);

    // Selection.
    CandidateReport report;
    CHECK(!choose_candidate({a,b},{a,b},1,report));
    CHECK(report.ordinal==1 && report.first==2 && report.second==2 && report.compared==2);
    CHECK(report.stable==Relation::same && report.inventory==Relation::same);
    CHECK(report.others[0].overall==Relation::different && report.others[1].overall==Relation::same);
    CHECK(is(choose_candidate({a,b},{a,b},2,report),"candidate_out_of_range"));
    CHECK(is(choose_candidate({a,b},{a,b},-1,report),"candidate_out_of_range") && !report.compared);
    CHECK(is(choose_candidate({},{},0,report),"no_hardware_encoder"));
    CHECK(report.inventory==Relation::unknown);
    CHECK(is(choose_candidate({a,{}},{a,{}},1,report),"candidate_missing"));

    // The enumeration changed in length, order or content.
    CHECK(is(choose_candidate({a,b},{a},0,report),"candidate_enumeration_changed"));
    CHECK(report.inventory==Relation::unknown);
    CHECK(is(choose_candidate({},{a},0,report),"candidate_enumeration_changed"));
    CHECK(is(choose_candidate({a,b},{b,a},0,report),"candidate_enumeration_changed"));
    CHECK(is(choose_candidate({a,b},{a,{}},0,report),"candidate_enumeration_changed"));
    // A difference behind an unknown entry is still a difference.
    CHECK(is(choose_candidate({entry(1,nullptr),b},{entry(1,nullptr),a},0,report),
             "candidate_enumeration_changed"));

    // Duplicates and unknown identities can run, but prove no complete inventory.
    CHECK(!choose_candidate({a,a},{a,a},1,report));
    CHECK(report.same_pairs==1 && report.inventory==Relation::different);
    CHECK(!choose_candidate({entry(1,nullptr),b},{entry(1,nullptr),b},0,report));
    CHECK(report.stable==Relation::unknown && report.inventory==Relation::unknown);
    CHECK(!choose_candidate({entry(1,nullptr),entry(1,nullptr)},{entry(1,nullptr),entry(1,nullptr)},0,report));
    CHECK(report.unknown_pairs==1 && !report.same_pairs);

    // Limits.
    std::vector<CandidateFacts> many;
    for (int i=0;i<32;++i) many.push_back(entry(i,L"x"));
    CHECK(!choose_candidate(many,many,31,report) && report.compared==32);
    CHECK(report.inventory==Relation::same);
    many.push_back(entry(32,L"x"));
    CHECK(!choose_candidate(many,many,31,report) && report.compared==32);
    CHECK(report.inventory==Relation::unknown); // The last one cannot be selected.
    CHECK(is(choose_candidate(many,many,32,report),"candidate_out_of_range"));

    // Every parameter set of a packet, for both depths.
    const Bytes vps{0x40,0x01,0x0c}, pps{0x44,0x01,0xc1}, idr{0x26,0x01,0x80,0x11}, trail{0x02,0x01,0x80};
    for (unsigned depth : {10u,8u}) {
        const auto good=set(depth,true), silent=set(depth,false);
        Sps parsed;
        CHECK(parse_sps(good.data(),good.size(),parsed)==SpsParse::ok && parsed.luma_depth==depth);

        // One candidate opens and then fails on colour. Another one, in a run of
        // its own, passes. The verdicts do not mix.
        SpsLog log;
        Stream first(depth,&log,0);
        CHECK(is(first.add(join({vps,silent,pps,idr})),"sps_color_missing") && !first.signal.verified());
        Stream second(depth,&log,1);
        CHECK(!second.add(join({vps,good,pps,idr})) && second.signal.verified());
        CHECK(second.picture && second.key && second.counts.prefix_sps);
        Stream late(depth,nullptr,0);
        CHECK(!late.add(join({idr,good})) && late.counts.sps==1 && !late.counts.prefix_sps);
        CHECK(second.counts.vps==1 && second.counts.sps==1 && second.counts.pps==1);
        CHECK(log.size==2 && log.records[0].token && !log.records[1].token);

        // A later key picture without a set is visible, and proves nothing new.
        CHECK(!second.add(join({idr})) && second.key && !second.counts.sps);
        CHECK(!second.add(join({trail})) && second.picture && !second.key);
        second.signal.renew(); // After a format change the old set is not enough.
        CHECK(!second.add(join({idr})) && !second.signal.verified());
        CHECK(!second.add(join({good,idr})) && second.signal.verified());

        // Changes in the middle of the stream, before or behind the first slice.
        for (const auto& changed : {silent,set(depth,true,true),set(depth,true,false,18),
                                    set(depth==8 ? 10 : 8,true)}) {
            Stream before(depth,nullptr,0), behind(depth,nullptr,0), start(depth,nullptr,0);
            CHECK(!before.add(join({vps,good,pps,idr})) && !behind.add(join({vps,good,pps,idr})));
            CHECK(is(before.add(join({changed,trail})),"sps_signal_changed"));
            CHECK(is(behind.add(join({trail,changed})),"sps_signal_changed") && !behind.signal.verified());
            CHECK(start.add(join({good,idr,changed,idr})) && !start.signal.verified());
        }
        // Several good sets and slices. The first slice decides about the key.
        Stream several(depth,nullptr,0);
        CHECK(!several.add(join({good,good,idr,idr,trail})) && several.key && several.counts.sps==2);
        auto cut=good;
        cut.resize(cut.size()/2);
        CHECK(is(several.add(join({trail,cut})),"sps_truncated"));
    }

    // Start codes at every distance, against the plain definition.
    for (std::size_t length=0;length<12;++length)
        for (std::size_t at=0;at+3<=length;++at)
            for (std::uint8_t fill : {std::uint8_t{0},std::uint8_t{1},std::uint8_t{2},std::uint8_t{0xff}}) {
                Bytes data(length,fill);
                data[at]=data[at+1]=0; data[at+2]=1;
                std::size_t expected=length;
                for (std::size_t i=0;i+3<=length && expected==length;++i)
                    if (!data[i] && !data[i+1] && data[i+2]==1) expected=i;
                CHECK(find_start_code(data.data(),length,0)==expected);
            }
    return 0;
}
