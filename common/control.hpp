// AC-014–017. Negotiated protocols 5 through 8. Fixed little-endian records.
// 'B' remains the single-byte speed request. No device strings in requests.
#pragma once
#include "wire.hpp"
#include <cstring>
#include <cstddef>

namespace fr {
inline constexpr uint32_t Control = 7;
enum Result : uint32_t { Snapshot = 0, Saved = 1, Rejected = 2,
                         RestartAccepted = 3, Restarted = 4, RestartFailed = 5, RestartUnconfirmed = 6 };
enum CursorStatus : uint32_t { CursorUnknown=0, CursorApplied=1, CursorUnsupported=2, CursorFailed=3 };
struct Request {
    uint32_t op, id, revision, mbps, fps;
    uint32_t capture=0; // v6 apply: 1 = display only, 2 = automatic app capture
    uint32_t cursors=0; // v7 masks: 1 for desktop, 2 for app
};
struct Report {
    uint32_t result, id, revision, mbps, fps, width, height;
    char display[512], playback[512];
    uint32_t capture=0, active=0; // v6+. Active is independent of the stored option.
    uint32_t cursors=0, cursor_status=0; // v7 saved mask and active backend status
    // v8. A change of loopback generation is a boundary even at equal channel counts.
    // State: opening, running, no endpoint, unsupported format, capture error.
    uint32_t audio_state=0, audio_epoch=0;
};
enum CaptureState : uint32_t { Waiting=0, DesktopFrames=1, AppFrames=2, Retrying=3 };

// AC-026. The v5 wire records are byte-for-byte prefixes. Always receive
// into zero-initialized storage and never send appended fields to old peers.
constexpr size_t request_size(int protocol) {
    return (protocol==8 || protocol==7) ? sizeof(Request) : protocol==6 ? offsetof(Request,cursors) :
           protocol==5 ? offsetof(Request,capture) : 0;
}
constexpr size_t report_size(int protocol) {
    return protocol==8 ? sizeof(Report) : protocol==7 ? offsetof(Report,audio_state) : protocol==6 ? offsetof(Report,cursors) :
           protocol==5 ? offsetof(Report,capture) : 0;
}
static_assert(request_size(8)==28 && report_size(8)==1076);
static_assert(request_size(5)==20 && report_size(5)==1052);
static_assert(request_size(6)==24 && report_size(6)==1060);
static_assert(request_size(7)==28 && report_size(7)==1068);

constexpr bool requested_capture(const Request& q,bool previous) {
    return q.capture ? q.capture==2 : previous;
}

// AC-018. Both peers use the same rule after a committed rate change.
constexpr bool restart_capture(uint32_t w,uint32_t h,uint32_t old_fps,uint32_t old_mbps,
                               uint32_t fps,uint32_t mbps) {
    return fps!=old_fps || choose(w,h,old_fps,old_mbps)!=choose(w,h,fps,mbps);
}

constexpr Header control_header(int protocol=5) {
    return {signature,Control,uint32_t(report_size(protocol)),0,0,0,0,0};
}
constexpr bool valid_control(const Header &h,int protocol=5) {
    return h.magic==signature && h.type==Control && h.size && h.size==report_size(protocol) &&
           !h.width && !h.height && !h.frames && !h.timestamp && !h.sequence && !h.fps && !h.profile;
}
constexpr bool valid_rates(uint32_t mbps,uint32_t fps) {
    return mbps && mbps<=100000 && fps && fps<=240;
}
constexpr bool valid_request(const Request &q,int protocol=5) {
    if (!request_size(protocol) || !q.id || q.cursors>(protocol>=7 ? 3u : 0u)) return false;
    // No settings payload is permitted on a one-shot request.
    if (q.op=='U' || q.op=='V')
        return protocol==8 && q.revision && !q.mbps && !q.fps && !q.capture && !q.cursors;
    if (q.op=='R') return !q.revision && !q.mbps && !q.fps && !q.capture && !q.cursors;
    return q.op=='A' && q.revision && valid_rates(q.mbps,q.fps) &&
           (protocol>=6 ? (q.capture==1 || q.capture==2) : !q.capture);
}
constexpr bool valid_report(const Report &r,int protocol=5) {
    if (protocol==8) {
        if (r.audio_state>4 || r.result>RestartUnconfirmed) return false;
    } else if (r.audio_state || r.audio_epoch || r.result>Rejected) return false;
    if (protocol>=7) {
        if (r.cursors>3 || r.cursor_status>CursorFailed) return false;
    } else if (r.cursors || r.cursor_status) return false;
    if (protocol>=6 && protocol<=8) {
        if ((r.capture!=1 && r.capture!=2) || r.active>Retrying ||
            (r.capture==1 && (r.active==AppFrames || r.active==Retrying))) return false;
    } else if (protocol!=5 || r.capture || r.active) return false;
    return (r.id || r.result==Snapshot) && r.revision &&
           valid_rates(r.mbps,r.fps) && r.width && r.height &&
           r.display[511]==0 && r.playback[511]==0;
}
} // namespace fr
