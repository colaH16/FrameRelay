#pragma once
#include <cstdint>
#include <optional>

namespace automatic {
// AC-029. Signed physical screen rectangle, e.g. from GetClientRect mapped to
// the screen, MONITORINFO::rcMonitor, DWMWA_EXTENDED_FRAME_BOUNDS or GetWindowRect.
struct Rect {
    int32_t l=0, t=0, r=0, b=0;
    bool operator==(const Rect&) const = default;
};

// Source box for a local texture copy (same layout as D3D11_BOX x/y).
struct Box {
    uint32_t left=0, top=0, right=0, bottom=0;
    bool operator==(const Box&) const = default;
    constexpr uint32_t width() const { return right-left; }
    constexpr uint32_t height() const { return bottom-top; }
    // Non-empty and inside both the frame's ContentSize and the texture.
    constexpr bool fits(int32_t content_w,int32_t content_h,uint32_t tex_w,uint32_t tex_h) const {
        return left<right && top<bottom && content_w>0 && content_h>0
            && right<=uint32_t(content_w) && bottom<=uint32_t(content_h)
            && right<=tex_w && bottom<=tex_h;
    }
};

namespace detail {
struct Extent { int64_t w=0, h=0; };
// 64-bit arithmetic: r-l of two int32 values can overflow int32.
constexpr std::optional<Extent> extent(const Rect& r) {
    const int64_t w=int64_t(r.r)-r.l, h=int64_t(r.b)-r.t;
    if (w<=0 || h<=0 || w>INT32_MAX || h>INT32_MAX) return std::nullopt;
    return Extent{w,h};
}
constexpr bool contains(const Rect& o,const Rect& i) {
    return o.l<=i.l && o.t<=i.t && i.r<=o.r && i.b<=o.b;
}
} // namespace detail

// Proves where the client lies inside the WGC item. The item may be larger
// than the client (3442x1472 for a 3440x1440 client); the offset comes only
// from a window metric whose size equals the item exactly and that contains
// the client. Two such metrics must agree on the origin. No fixed offsets.
constexpr std::optional<Box> client_box(Rect client,Rect monitor,
                                        int32_t item_w,int32_t item_h,
                                        std::optional<Rect> frame,
                                        std::optional<Rect> window) {
    const auto c=detail::extent(client);
    if (!c || !detail::extent(monitor) || item_w<=0 || item_h<=0) return std::nullopt;
    if (!(client==monitor)) return std::nullopt;  // must fill the primary monitor
    if (item_w==c->w && item_h==c->h)
        return Box{0,0,uint32_t(c->w),uint32_t(c->h)};
    const std::optional<Rect>* candidates[]={&frame,&window};
    std::optional<Rect> origin;
    for (const auto* candidate : candidates) {
        if (!*candidate) continue;
        const Rect& r=**candidate;
        const auto e=detail::extent(r);
        if (!e) return std::nullopt;  // invalid metric: do not guess
        if (e->w!=item_w || e->h!=item_h) continue;
        if (!detail::contains(r,client)) return std::nullopt;
        if (origin && (origin->l!=r.l || origin->t!=r.t)) return std::nullopt;
        origin=r;
    }
    if (!origin) return std::nullopt;
    // Containment bounds x+w by item_w and y+h by item_h; both fit in uint32.
    const int64_t x=int64_t(client.l)-origin->l, y=int64_t(client.t)-origin->t;
    return Box{uint32_t(x),uint32_t(y),uint32_t(x+c->w),uint32_t(y+c->h)};
}
} // namespace automatic
