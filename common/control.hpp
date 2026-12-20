// AC-014–017. Negotiated protocol 5 only. Fixed little-endian records.
// 'B' remains the single-byte speed request. No device strings in requests.
#pragma once
#include "wire.hpp"
#include <cstring>

namespace fr {
inline constexpr uint32_t Control = 7;
enum Result : uint32_t { Snapshot = 0, Saved = 1, Rejected = 2 };
struct Request {
    uint32_t op, id, revision, mbps, fps;
};
struct Report {
    uint32_t result, id, revision, mbps, fps, width, height;
    char display[512], playback[512];
};
static_assert(sizeof(Request)==20 && sizeof(Report)==1052);

constexpr Header control_header() {
    return {signature,Control,sizeof(Report),0,0,0,0,0};
}
constexpr bool valid_control(const Header &h) {
    return h.magic==signature && h.type==Control && h.size==sizeof(Report) &&
           !h.width && !h.height && !h.frames && !h.timestamp && !h.sequence && !h.fps && !h.profile;
}
constexpr bool valid_rates(uint32_t mbps,uint32_t fps) {
    return mbps && mbps<=100000 && fps && fps<=240;
}
constexpr bool valid_request(const Request &q) {
    if (!q.id) return false;
    if (q.op=='R') return !q.revision && !q.mbps && !q.fps;
    return q.op=='A' && q.revision && valid_rates(q.mbps,q.fps);
}
constexpr bool valid_report(const Report &r) {
    return r.result<=Rejected && (r.id || r.result==Snapshot) && r.revision &&
           valid_rates(r.mbps,r.fps) && r.width && r.height &&
           r.display[511]==0 && r.playback[511]==0;
}
} // namespace fr
