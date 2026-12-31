#pragma once
// AC-163. Portable decisions of the oneVPL query. No Windows or Intel headers,
// so that tests cover them on any system. Whatever is not proven is a failure.
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace fr41::vpl {

// --- Runtime location -------------------------------------------------------

constexpr wchar_t lower(wchar_t c) { return c>=L'A' && c<=L'Z' ? static_cast<wchar_t>(c+32) : c; }

constexpr bool same_text(std::wstring_view a,std::wstring_view b)
{
    if (a.size()!=b.size()) return false;
    for (std::size_t i=0;i<a.size();++i)
        if (lower(a[i])!=lower(b[i])) return false;
    return true;
}

constexpr int hex_digit(wchar_t c)
{
    c=lower(c);
    if (c>=L'0' && c<=L'9') return c-L'0';
    return c>=L'a' && c<=L'f' ? c-L'a'+10 : -1;
}

// Matches PCI\VEN_8086&DEV_xxxx, followed by another field or nothing.
constexpr bool is_intel_instance(std::wstring_view id,std::uint32_t device)
{
    constexpr std::wstring_view prefix=L"PCI\\VEN_8086&DEV_";
    if (id.size()<prefix.size()+4 || !same_text(id.substr(0,prefix.size()),prefix)) return false;
    std::uint32_t value=0;
    for (std::size_t i=0;i<4;++i) {
        const int digit=hex_digit(id[prefix.size()+i]);
        if (digit<0) return false;
        value=value*16+static_cast<std::uint32_t>(digit);
    }
    const auto rest=id.substr(prefix.size()+4);
    return value==device && (rest.empty() || rest[0]==L'&' || rest[0]==L'\\');
}

// Accepts only a plain folder below root, which has no trailing separator. One
// to four names of letters, digits, '.', '_' and '-'. This leaves no room for
// "..", other drives, streams, device paths, wildcards or variables.
constexpr bool is_package_folder(std::wstring_view root,std::wstring_view path)
{
    if (root.empty() || path.size()<=root.size()+1 || !same_text(path.substr(0,root.size()),root) ||
        path[root.size()]!=L'\\')
        return false;
    path.remove_prefix(root.size()+1);
    if (path.back()==L'\\') path.remove_suffix(1);
    for (int depth=0;depth<4;++depth) {
        const auto end=path.find(L'\\');
        const auto name=path.substr(0,end);
        if (name.empty() || name.front()==L'.' || name.back()==L'.') return false;
        for (const wchar_t c : name) {
            const auto l=lower(c);
            if (!(l>=L'a' && l<=L'z') && !(l>=L'0' && l<=L'9') && l!=L'.' && l!=L'_' && l!=L'-')
                return false;
        }
        if (end==path.npos) return true;
        path.remove_prefix(end+1);
    }
    return false;
}

// --- Implementation identity ------------------------------------------------

// The runtime reports "DEVICE" or "DEVICE/INDEX" with a hexadecimal device.
constexpr bool is_device_text(const char* text,std::size_t capacity,std::uint32_t device)
{
    std::uint32_t value=0;
    for (std::size_t i=0;i<capacity;++i) {
        if (!text[i] || text[i]=='/') return i && value==device;
        const int digit=i<8 ? hex_digit(static_cast<wchar_t>(static_cast<unsigned char>(text[i]))) : -1;
        if (digit<0) return false;
        value=value*16+static_cast<std::uint32_t>(digit);
    }
    return false; // Not terminated.
}

struct Candidate {
    bool intel=false, hardware=false, d3d11=false, device=false, luid=false;
};

inline constexpr int no_match=-1, ambiguous=-2;

// The one implementation with every property proven.
constexpr int choose(const Candidate* list,std::size_t count)
{
    int chosen=no_match;
    for (std::size_t i=0;i<count;++i) {
        const auto& c=list[i];
        if (!c.intel || !c.hardware || !c.d3d11 || !c.device || !c.luid) continue;
        if (chosen!=no_match) return ambiguous;
        chosen=static_cast<int>(i);
    }
    return chosen;
}

// MFXQueryIMPL: hardware on one of four devices, through Direct3D 11.
constexpr bool is_hardware_d3d11(std::int32_t impl)
{
    const auto base=impl&0xff;
    return (base==2 || (base>=5 && base<=7)) && (impl&~0xff)==0x300;
}

// Values of mfxMediaAdapterType. The Windows source checks them.
inline constexpr std::uint32_t media_integrated=0, media_discrete=1, media_unknown=0xffff;

// D-287. 8 bits are allowed on integrated graphics only.
constexpr bool allows_depth(std::uint32_t depth,std::uint32_t media_type)
{
    return depth!=8 || media_type==media_integrated;
}

// --- Query result -----------------------------------------------------------

enum class Need : unsigned char { observe, format, color };
enum class Change : unsigned char { same, observed, zeroed, modified };

struct Field {
    const char* name=nullptr;
    std::uint64_t requested=0, returned=0;
    Need need=Need::observe;
};

// Fields that were left to the runtime are reported but never judged.
constexpr Change compare(const Field& f)
{
    if (f.requested==f.returned) return Change::same;
    if (f.need==Need::observe) return Change::observed;
    return f.returned ? Change::modified : Change::zeroed;
}

struct Changes { unsigned format=0, color=0; };

constexpr Changes count_changes(const Field* fields,std::size_t count)
{
    Changes n;
    for (std::size_t i=0;i<count;++i) {
        const auto change=compare(fields[i]);
        if (change==Change::same || change==Change::observed) continue;
        ++(fields[i].need==Need::color ? n.color : n.format);
    }
    return n;
}

// Kilobits per second with the multiplier applied. Zero means one.
constexpr std::uint64_t kbps(std::uint32_t value,std::uint32_t multiplier)
{
    return std::uint64_t{value}*(multiplier ? multiplier : 1);
}

// Values of mfxStatus. The Windows source checks them against the header.
inline constexpr int status_none=0, status_unsupported=-3, status_device_lost=-13,
    status_incompatible=-14, status_invalid=-15, status_device_failed=-17, status_gpu_hang=-21,
    warning_partial=4, warning_incompatible=5;

constexpr bool is_device_failure(int status)
{
    return status==status_device_lost || status==status_device_failed || status==status_gpu_hang;
}

inline constexpr const char* supported="query_supported";

constexpr const char* verdict(int status,Changes changes)
{
    if (is_device_failure(status)) return "vpl_query_device_failed";
    if (status==status_unsupported) return "vpl_query_unsupported";
    if (status==status_invalid || status==status_incompatible) return "vpl_query_invalid_param";
    if (status<0) return "vpl_query_failed";
    if (status==warning_partial) return "vpl_query_partial_acceleration";
    if (status==warning_incompatible) return "vpl_query_adjusted";
    if (status!=status_none) return "vpl_query_warning";
    if (changes.format) return "vpl_query_format_changed";
    if (changes.color) return "vpl_query_color_changed";
    return supported;
}

} // namespace fr41::vpl
