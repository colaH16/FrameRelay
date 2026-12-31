#pragma once
// AC-162. Reads the parameter sets of an HEVC stream and decides whether they
// prove the requested signal. Portable, reads headers only, never pixels.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace fr41 {

constexpr std::size_t kSpsLimit=std::size_t{1}<<20;

// Unsupported: an extension that is not read, so the rest cannot be checked.
enum class SpsParse : std::uint8_t { ok, truncated, invalid, unsupported };
// The last section that was read completely. Later fields are unknown.
enum class SpsStage : std::uint8_t { none, profile, picture, coding, color, complete };

struct Sps {
    SpsStage stage=SpsStage::none;
    std::uint32_t profile=0, compatible=0, chroma=0, luma_depth=0, chroma_depth=0;
    std::uint64_t width=0, height=0;
    // Absent and explicitly unspecified (2) are different findings.
    bool vui=false, signal=false, described=false, full_range=false;
    std::uint32_t primaries=2, transfer=2, matrix=2;
    bool operator==(const Sps&) const=default;
};

namespace detail {

class BitReader {
public:
    BitReader(const std::uint8_t* data,std::size_t size) : data_(data), bits_(size*8) {}
    bool good() const { return state_==SpsParse::ok; }
    SpsParse state() const { return state_; }
    std::size_t left() const { return bits_-at_; }
    void invalidate() { if (good()) state_=SpsParse::invalid; }
    std::uint32_t bits(unsigned count) {
        if (!take(count)) return 0;
        std::uint64_t value=0;
        for (unsigned i=0;i<count;++i,++at_)
            value=(value<<1)|((data_[at_/8]>>(7-at_%8))&1u);
        return static_cast<std::uint32_t>(value);
    }
    bool flag() { return bits(1)!=0; }
    void skip(std::size_t count) { if (take(count)) at_+=count; }
    std::uint32_t ue() {
        unsigned zeros=0;
        while (good() && !flag())
            if (++zeros>31) invalidate();
        if (!good()) return 0;
        return ((1u<<zeros)-1u)+bits(zeros);
    }
    // For values that the specification limits. A larger value is malformed.
    std::uint32_t ue(std::uint32_t limit) {
        const auto value=ue();
        if (value>limit) invalidate();
        return good() ? value : 0;
    }

private:
    bool take(std::size_t count) {
        if (good() && count>left()) state_=SpsParse::truncated;
        return good();
    }
    const std::uint8_t* data_;
    std::size_t bits_, at_=0;
    SpsParse state_=SpsParse::ok;
};

inline void skip_scaling_lists(BitReader& r)
{
    for (unsigned size=0;size<4;++size)
        for (unsigned matrix=0;matrix<6 && r.good();matrix+=size==3 ? 3 : 1) {
            if (!r.flag()) { r.ue(); continue; }
            const unsigned count=std::min(64u,1u<<(4+(size<<1)));
            if (size>1) r.ue(); // se(v) has the same length as ue(v).
            for (unsigned i=0;i<count && r.good();++i) r.ue();
        }
}

// Short-term reference picture sets can be predicted from the previous set, so
// their length is known only if the actual deltas are tracked.
inline void skip_reference_sets(BitReader& r)
{
    const auto sets=r.ue(64);
    std::vector<std::int64_t> previous;
    for (std::uint32_t set=0;set<sets && r.good();++set) {
        std::vector<std::int64_t> current;
        if (set && r.flag()) {
            const bool negative=r.flag();
            const std::int64_t magnitude=static_cast<std::int64_t>(r.ue(32767))+1;
            const std::int64_t shift=negative ? -magnitude : magnitude;
            for (std::size_t j=0;j<=previous.size() && r.good();++j) {
                const bool used=r.flag();
                const bool keep=used || r.flag();
                const std::int64_t delta=(j<previous.size() ? previous[j] : 0)+shift;
                if (keep && delta) current.push_back(delta);
            }
            // Past pictures first, each group by increasing distance.
            std::sort(current.begin(),current.end(),[](std::int64_t a,std::int64_t b) {
                if ((a<0)!=(b<0)) return a<0;
                return a<0 ? a>b : a<b;
            });
        } else {
            const auto past=r.ue(16), future=r.ue(16);
            std::int64_t delta=0;
            for (std::uint32_t i=0;i<past && r.good();++i) {
                delta-=static_cast<std::int64_t>(r.ue(32767))+1;
                r.skip(1);
                current.push_back(delta);
            }
            delta=0;
            for (std::uint32_t i=0;i<future && r.good();++i) {
                delta+=static_cast<std::int64_t>(r.ue(32767))+1;
                r.skip(1);
                current.push_back(delta);
            }
        }
        if (current.size()>16) { r.invalidate(); return; }
        previous=std::move(current);
    }
}

inline void skip_hrd(BitReader& r,std::uint32_t layers)
{
    const bool nal=r.flag(), vcl=r.flag();
    bool pictures=false; // Sub-picture parameters.
    if (nal || vcl) {
        pictures=r.flag();
        if (pictures) r.skip(8+5+1+5);
        r.skip(4+4);
        if (pictures) r.skip(4);
        r.skip(5+5+5);
    }
    for (std::uint32_t i=0;i<=layers && r.good();++i) {
        const bool general=r.flag();
        const bool fixed=general || r.flag();
        bool low_delay=false;
        if (fixed) r.ue();
        else low_delay=r.flag();
        const std::uint32_t count=low_delay ? 1 : r.ue(31)+1;
        for (unsigned kind=0;kind<unsigned{nal}+unsigned{vcl};++kind)
            for (std::uint32_t j=0;j<count && r.good();++j) {
                r.ue(); r.ue();
                if (pictures) { r.ue(); r.ue(); }
                r.skip(1);
            }
    }
}

} // namespace detail

// nal includes the two byte NAL header but no start code. The whole parameter
// set must be well formed up to its stop bit, not only the part before the
// colour description. After a failure sps holds the sections up to sps.stage.
inline SpsParse parse_sps(const std::uint8_t* nal,std::size_t size,Sps& sps)
{
    sps={};
    if (size>kSpsLimit) return SpsParse::invalid;
    while (size>2 && !nal[size-1]) --size; // trailing_zero_8bits
    if (size<3) return SpsParse::truncated;
    // SPS of the base layer, temporal layer 0.
    if (nal[0]!=0x42 || nal[1]!=0x01) return SpsParse::invalid;

    std::vector<std::uint8_t> rbsp;
    rbsp.reserve(size-2);
    unsigned zeros=0;
    for (std::size_t i=2;i<size;++i) {
        if (zeros>=2 && nal[i]<3) return SpsParse::invalid; // Never inside a NAL unit.
        if (zeros>=2 && nal[i]==3) {
            // An escape is valid only in front of a byte that needs it.
            if (i+1==size) return SpsParse::truncated;
            if (nal[i+1]>3) return SpsParse::invalid;
            zeros=0;
            continue;
        }
        zeros=nal[i] ? 0 : zeros+1;
        rbsp.push_back(nal[i]);
    }

    detail::BitReader r(rbsp.data(),rbsp.size());
    r.skip(4);
    const auto layers=r.bits(3); // sps_max_sub_layers_minus1
    r.skip(1);
    if (layers>6) r.invalidate();
    if (!r.good()) return r.state();

    r.skip(3);
    sps.profile=r.bits(5);
    sps.compatible=r.bits(32);
    r.skip(48+8); // Constraint flags and level.
    std::array<bool,8> layer_profile{}, layer_level{};
    for (std::uint32_t i=0;i<layers;++i) {
        layer_profile[i]=r.flag();
        layer_level[i]=r.flag();
    }
    if (layers) r.skip(std::size_t{2}*(8-layers));
    for (std::uint32_t i=0;i<layers;++i) {
        if (layer_profile[i]) r.skip(88);
        if (layer_level[i]) r.skip(8);
    }
    if (!r.good()) return r.state();
    sps.stage=SpsStage::profile;

    r.ue(15);
    sps.chroma=r.ue(3);
    if (sps.chroma==3) r.skip(1);
    sps.width=r.ue(65535);
    sps.height=r.ue(65535);
    if (r.flag()) {
        const std::uint64_t unit_x=sps.chroma==1 || sps.chroma==2 ? 2 : 1;
        const std::uint64_t unit_y=sps.chroma==1 ? 2 : 1;
        const std::uint64_t left=r.ue(65535), right=r.ue(65535), top=r.ue(65535), bottom=r.ue(65535);
        const auto crop_x=unit_x*(left+right), crop_y=unit_y*(top+bottom);
        if (r.good() && (crop_x>=sps.width || crop_y>=sps.height)) r.invalidate();
        if (r.good()) {
            sps.width-=crop_x;
            sps.height-=crop_y;
        }
    }
    sps.luma_depth=r.ue(8)+8;
    sps.chroma_depth=r.ue(8)+8;
    if (!r.good()) return r.state();
    sps.stage=SpsStage::picture;

    const auto poc_bits=r.ue(12)+4;
    for (std::uint32_t i=r.flag() ? 0 : layers;i<=layers && r.good();++i) { r.ue(); r.ue(); r.ue(); }
    for (int i=0;i<6;++i) r.ue();
    if (r.flag() && r.flag()) detail::skip_scaling_lists(r);
    r.skip(2);
    if (r.flag()) { r.skip(8); r.ue(); r.ue(); r.skip(1); }
    detail::skip_reference_sets(r);
    if (r.flag()) {
        const auto count=r.ue(32);
        r.skip(std::size_t{count}*(poc_bits+1));
    }
    r.skip(2);
    if (!r.good()) return r.state();
    sps.stage=SpsStage::coding;

    const bool vui=r.flag();
    if (vui) {
        if (r.flag() && r.bits(8)==255) r.skip(32);
        if (r.flag()) r.skip(1);
        const bool signal=r.flag();
        bool described=false;
        if (signal) {
            r.skip(3);
            sps.full_range=r.flag();
            described=r.flag();
            if (described) {
                sps.primaries=r.bits(8);
                sps.transfer=r.bits(8);
                sps.matrix=r.bits(8);
            }
        }
        sps.signal=signal;
        sps.described=described;
    }
    sps.vui=vui;
    if (!r.good()) return r.state();
    sps.stage=SpsStage::color;

    if (vui) {
        if (r.flag()) { r.ue(5); r.ue(5); }                 // Chroma location.
        r.skip(3);
        if (r.flag()) for (int i=0;i<4;++i) r.ue();         // Default display window.
        if (r.flag()) {                                     // Timing.
            r.skip(64);
            if (r.flag()) r.ue();
            if (r.flag()) detail::skip_hrd(r,layers);
        }
        if (r.flag()) {                                     // Bitstream restrictions.
            r.skip(3);
            for (int i=0;i<5;++i) r.ue();
        }
    }
    if (r.flag()) {
        const bool range=r.flag(), multilayer=r.flag();
        const bool opaque=r.bits(6)!=0; // 3D, screen content and reserved ones.
        if (r.good() && opaque) return SpsParse::unsupported;
        if (range) r.skip(9);
        if (multilayer) r.skip(1);
    }
    if (!r.flag()) r.invalidate(); // Stop bit, then zeros up to the end of the byte.
    if (r.good() && (r.left()>7 || r.bits(static_cast<unsigned>(r.left())))) r.invalidate();
    if (!r.good()) return r.state();
    sps.stage=SpsStage::complete;
    return SpsParse::ok;
}

// ---------------------------------------------------------------------------
// Annex B.

// Position of the next 00 00 01, or size if there is none.
inline std::size_t find_start_code(const std::uint8_t* data,std::size_t size,std::size_t from)
{
    for (std::size_t i=from;size>=3 && i<=size-3;) {
        if (data[i+2]>1) i+=3; // No start code can contain this byte.
        else if (!data[i] && !data[i+1] && data[i+2]==1) return i;
        else ++i;
    }
    return size;
}

enum class NalScan : std::uint8_t { ok, framing, malformed, rejected };
struct NalCounts { unsigned vps=0, sps=0, pps=0; bool prefix_sps=false; };

// AC-165. Reads the whole packet and passes every SPS to use, also behind the
// first coded slice. use returns false to stop. The first slice decides whether
// the picture is a key.
template <class Use>
NalScan scan_nals(const std::uint8_t* data,std::size_t size,bool& picture,bool& key,Use&& use,
                  NalCounts* counts=nullptr)
{
    bool sliced=false;
    std::size_t zeros=0;
    while (zeros<size && !data[zeros]) ++zeros;
    if (zeros<2 || zeros>=size || data[zeros]!=1) return NalScan::framing;
    for (auto at=zeros+1;at<size;) {
        if (size-at<2 || (data[at]&0x80)) return NalScan::malformed;
        const unsigned type=(data[at]>>1)&0x3f;
        if (type<32 && !sliced) {
            sliced=picture=true;
            key=type>=16 && type<=21; // BLA, IDR and CRA.
        }
        const auto end=find_start_code(data,size,at);
        if (end-at<2) return NalScan::malformed;
        if (counts) {
            counts->vps+=type==32;
            counts->sps+=type==33;
            if (!sliced && type==33) counts->prefix_sps=true;
            counts->pps+=type==34;
        }
        if (type==33 && !use(data+at,end-at)) return NalScan::rejected;
        if (end==size) break;
        at=end+3;
    }
    return NalScan::ok;
}

// ---------------------------------------------------------------------------
// Judgement.

struct SpsExpect {
    std::uint32_t profile=2;
    bool exact_profile=false; // Otherwise a compatibility flag is enough.
    std::uint32_t chroma=1, depth=10;
    std::uint64_t width=0, height=0;
    bool hdr=true;
};

enum class ColorField : std::uint8_t { match, missing, unspecified, reserved, mismatch };
struct ColorCheck {
    ColorField range=ColorField::missing, primaries=ColorField::missing,
               transfer=ColorField::missing, matrix=ColorField::missing;
    bool operator==(const ColorCheck&) const=default;
};

// 6, 14 and 15 are the same curve as BT.709 under other names.
inline std::uint32_t transfer_curve(std::uint32_t code)
{
    return code==6 || code==14 || code==15 ? 1 : code;
}

inline ColorCheck check_color(const Sps& sps,bool hdr)
{
    ColorCheck result;
    if (sps.signal) result.range=sps.full_range ? ColorField::mismatch : ColorField::match;
    if (!sps.described) return result;
    const auto field=[](std::uint32_t value,std::uint32_t wanted,bool reserved) {
        return value==wanted ? ColorField::match : value==2 ? ColorField::unspecified
            : reserved ? ColorField::reserved : ColorField::mismatch;
    };
    const auto p=sps.primaries, t=sps.transfer, m=sps.matrix;
    result.primaries=field(p,hdr ? 9 : 1,p==0 || p==3 || (p>12 && p!=22));
    result.transfer=field(transfer_curve(t),hdr ? 16 : 1,t==0 || t==3 || t>18);
    result.matrix=field(m,hdr ? 9 : 1,m==3 || m>17);
    return result;
}

// Null if sps proves the request. negotiated tells whether the output type
// states all colour attributes, which only SDR accepts instead of a complete
// description in the stream. Contradictions take precedence over gaps.
inline const char* judge_sps(const Sps& sps,const SpsExpect& want,bool negotiated)
{
    if (sps.profile!=want.profile &&
        (want.exact_profile || !((sps.compatible>>(31-want.profile))&1u)))
        return "sps_profile_mismatch";
    if (sps.chroma!=want.chroma) return "sps_chroma_mismatch";
    if (sps.luma_depth!=want.depth || sps.chroma_depth!=want.depth) return "sps_depth_mismatch";
    if (sps.width!=want.width || sps.height!=want.height) return "sps_size_mismatch";

    const auto color=check_color(sps,want.hdr);
    const auto any=[&](ColorField state) {
        return color.primaries==state || color.transfer==state || color.matrix==state;
    };
    if (color.range==ColorField::mismatch || any(ColorField::mismatch)) return "sps_color_mismatch";
    if (any(ColorField::reserved)) return "sps_color_invalid";
    if (want.hdr) {
        if (any(ColorField::missing)) return "sps_color_missing";
        if (any(ColorField::unspecified)) return "sps_color_unspecified";
    } else if (!negotiated && (any(ColorField::missing) || any(ColorField::unspecified))) {
        return "color_unverified";
    }
    return nullptr;
}

// The same source must keep describing the same signal.
inline bool same_signal(const Sps& a,const Sps& b)
{
    return a.profile==b.profile && a.chroma==b.chroma && a.luma_depth==b.luma_depth &&
        a.chroma_depth==b.chroma_depth && a.width==b.width && a.height==b.height &&
        a.signal==b.signal && a.described==b.described && a.full_range==b.full_range &&
        a.primaries==b.primaries && transfer_curve(a.transfer)==transfer_curve(b.transfer) &&
        a.matrix==b.matrix;
}

// Different sources may differ in completeness, but not in what both state.
inline bool contradicts(const Sps& a,const Sps& b)
{
    const auto differ=[](std::uint32_t x,std::uint32_t y) { return x!=2 && y!=2 && x!=y; };
    return a.profile!=b.profile || a.chroma!=b.chroma || a.luma_depth!=b.luma_depth ||
        a.chroma_depth!=b.chroma_depth || a.width!=b.width || a.height!=b.height ||
        (a.signal && b.signal && a.full_range!=b.full_range) ||
        differ(a.primaries,b.primaries) || differ(transfer_curve(a.transfer),transfer_curve(b.transfer)) ||
        differ(a.matrix,b.matrix);
}

enum class SpsSource : std::uint8_t { stream, header }; // In-band, or from the media type.

struct SpsRecord {
    SpsSource source=SpsSource::stream;
    SpsParse parse=SpsParse::ok;
    Sps sps;
    ColorCheck color;
    const char* token=nullptr; // Null if accepted.
    int attempt=-1;
    unsigned count=0;          // Consecutive identical findings of this source.
};

// Bounded, does not allocate.
struct SpsLog {
    std::array<SpsRecord,16> records{};
    std::size_t size=0;
    unsigned dropped=0;
    void add(const SpsRecord& next) {
        for (auto i=size;i--;) {
            auto& last=records[i];
            if (last.source!=next.source || last.attempt!=next.attempt) continue;
            if (last.parse==next.parse && last.sps==next.sps && last.token==next.token) {
                ++last.count;
                return;
            }
            break;
        }
        if (size==records.size()) { ++dropped; return; }
        records[size]=next;
        records[size++].count=1;
    }
};

class SpsSignal {
public:
    void reset(const SpsExpect& want,SpsLog* log,int attempt) {
        *this=SpsSignal{};
        want_=want;
        log_=log;
        attempt_=attempt;
    }
    void negotiated(bool color) { negotiated_=color; }
    // After a format change the next packet needs evidence again. It must still
    // agree with what was seen before.
    void renew() { verified_=false; }
    bool verified() const { return verified_ && !failed_; }
    bool seen(SpsSource source) const { return seen_[index(source)]; }

    // Null if accepted. The first failure is final, later sets are only logged.
    const char* add(SpsSource source,const std::uint8_t* nal,std::size_t size) {
        SpsRecord record;
        record.source=source;
        record.attempt=attempt_;
        record.parse=parse_sps(nal,size,record.sps);
        // Also after a failure behind the colour section, for the report only.
        if (record.sps.stage>=SpsStage::color) record.color=check_color(record.sps,want_.hdr);
        const auto own=index(source), other=1-own;
        if (record.parse!=SpsParse::ok) {
            record.token=record.parse==SpsParse::truncated ? "sps_truncated"
                : record.parse==SpsParse::unsupported ? "sps_extension_unsupported" : "sps_malformed";
        } else {
            if (seen_[own] && !same_signal(last_[own],record.sps)) record.token="sps_signal_changed";
            else if (seen_[other] && contradicts(last_[other],record.sps)) record.token="sps_source_conflict";
            else record.token=judge_sps(record.sps,want_,negotiated_);
        }
        if (log_) log_->add(record);
        if (failed_) return failed_;
        failed_=record.token;
        if (!failed_) {
            last_[own]=record.sps;
            seen_[own]=verified_=true;
        }
        return failed_;
    }

private:
    static std::size_t index(SpsSource source) { return source==SpsSource::stream ? 0 : 1; }
    SpsExpect want_;
    SpsLog* log_=nullptr;
    int attempt_=-1;
    bool negotiated_=false, verified_=false;
    const char* failed_=nullptr;
    std::array<bool,2> seen_{};
    std::array<Sps,2> last_{};
};

} // namespace fr41
