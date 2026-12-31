#pragma once
// AC-165. Picks exactly one hardware transform out of an enumeration and tells
// what is known about its identity. Portable. The facts are compared in memory
// and never leave the process: the report holds only counts and verdicts.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace fr41 {

constexpr int kNoCandidate=-1; // Automatic selection, as in build 42.
constexpr int kMaxCandidate=31;
constexpr std::size_t kCandidateSlots=static_cast<std::size_t>(kMaxCandidate)+1;

enum class Relation : int { unknown=-1, different=0, same=1 };

struct CandidateFacts {
    bool present=false; // False for an empty entry of the enumeration.
    std::optional<std::array<std::uint8_t,16>> component; // CLSID.
    std::optional<std::wstring> url; // Opaque, compared as it is.
};

struct CandidateRelation {
    Relation component=Relation::unknown, url=Relation::unknown, overall=Relation::unknown;
};

template <class T> Relation compare_fact(const std::optional<T>& a,const std::optional<T>& b)
{
    if (!a || !b) return Relation::unknown;
    return *a==*b ? Relation::same : Relation::different;
}

// One difference is enough to tell two entries apart. They are the same only if
// everything is known and equal. Different entries can still share one physical
// encoder.
inline CandidateRelation relate(const CandidateFacts& a,const CandidateFacts& b)
{
    CandidateRelation result;
    if (!a.present || !b.present) {
        if (a.present!=b.present) result.overall=Relation::different;
        return result;
    }
    result.component=compare_fact(a.component,b.component);
    result.url=compare_fact(a.url,b.url);
    if (result.component==Relation::different || result.url==Relation::different)
        result.overall=Relation::different;
    else if (result.component==Relation::same && result.url==Relation::same)
        result.overall=Relation::same;
    return result;
}

// A diagnostic activation or preflight handoff must not cross entries,
// including two registrations with the same component but different URLs.
inline bool same_entry(const CandidateFacts* previous,const CandidateFacts& next)
{
    return previous && relate(*previous,next).overall==Relation::same;
}

struct CandidateReport {
    int ordinal=kNoCandidate; // Valid within this run only.
    unsigned first=0, second=0; // Entries of the two enumerations.
    Relation stable=Relation::unknown; // Both enumerations, entry by entry.
    unsigned same_pairs=0, unknown_pairs=0;
    // Same: every entry is selectable and distinct from all others, and the
    // enumeration is stable. Different: there are duplicates. Unknown: neither.
    // Only the first allows a claim that all candidates were tried.
    Relation inventory=Relation::unknown;
    std::array<CandidateRelation,kCandidateSlots> others{}; // Selected one against each entry.
    std::size_t compared=0;
};

// Null, or the reason why the request itself is refused.
inline const char* check_candidate_request(int candidate,bool hdr,bool p010)
{
    if (candidate==kNoCandidate) return nullptr;
    if (candidate<0 || candidate>kMaxCandidate) return "candidate_invalid";
    if (!hdr || !p010) return "candidate_requires_hdr_420";
    return nullptr;
}

// Whether entry index may be started at all. A fixed candidate has no successor.
constexpr bool candidate_allows(int candidate,std::size_t index)
{
    return candidate==kNoCandidate || (candidate>=0 && index==static_cast<std::size_t>(candidate));
}

// first and second are two enumerations with the same arguments. Null if the
// ordinal names one present entry and the enumeration did not change. Missing
// facts do not refuse the candidate, but they remain visible in the report.
inline const char* choose_candidate(const std::vector<CandidateFacts>& first,
                                    const std::vector<CandidateFacts>& second,
                                    int ordinal,CandidateReport& report)
{
    report={};
    report.ordinal=ordinal;
    report.first=static_cast<unsigned>(first.size());
    report.second=static_cast<unsigned>(second.size());

    report.stable=first.size()==second.size() ? Relation::same : Relation::different;
    for (std::size_t i=0;i<first.size() && report.stable!=Relation::different;++i) {
        const auto relation=relate(first[i],second[i]).overall;
        if (relation!=Relation::same) report.stable=relation;
    }

    for (std::size_t i=0;i<first.size();++i)
        for (std::size_t j=i+1;j<first.size();++j) {
            const auto relation=relate(first[i],first[j]).overall;
            report.same_pairs+=relation==Relation::same;
            report.unknown_pairs+=relation==Relation::unknown;
        }
    bool selectable=!first.empty() && first.size()<=kCandidateSlots;
    for (const auto& entry : first) selectable=selectable && entry.present;
    if (report.same_pairs) report.inventory=Relation::different;
    else if (selectable && report.stable==Relation::same && !report.unknown_pairs)
        report.inventory=Relation::same;

    if (first.empty() && second.empty()) return "no_hardware_encoder";
    if (report.stable==Relation::different) return "candidate_enumeration_changed";
    if (ordinal<0 || ordinal>kMaxCandidate || static_cast<std::size_t>(ordinal)>=first.size())
        return "candidate_out_of_range";
    const auto& chosen=first[static_cast<std::size_t>(ordinal)];
    if (!chosen.present) return "candidate_missing";
    for (;report.compared<first.size() && report.compared<report.others.size();++report.compared)
        report.others[report.compared]=relate(chosen,first[report.compared]);
    return nullptr;
}

} // namespace fr41
