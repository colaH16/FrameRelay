#pragma once
#include <cstdint>
#include <optional>

namespace automatic {
// Compare the complete client rectangle, in physical screen coordinates.
// A maximized window generally covers the work area, not the whole monitor.
constexpr bool covers(int l,int t,int r,int b,int ml,int mt,int mr,int mb) {
    return ml<mr && mt<mb && l==ml && t==mt && r==mr && b==mb;
}

enum class Scene { Desktop, Fullscreen, Ignore, Uncertain };
struct Target {
    uintptr_t handle = 0;
    uint32_t pid = 0;
    bool operator==(const Target&) const = default;
    explicit operator bool() const { return handle!=0; }
};

// AC-022. Enter an app immediately. Only leaving an app is debounced:
// starting a timer on entry would send desktop frames over the overlay.
struct Selector {
    Target target{};
    uint64_t leave_at=0;
    bool initialized=false;
    // AC-024. Explicit opt-out is immediate, even during a failed WGC
    // attempt. Video::poll discards the old driver on a target change.
    bool display_only() {
        target={};
        leave_at=0;
        initialized=true;
        return true;
    }
    bool update(Scene scene,Target observed,std::optional<bool> current_full,uint64_t ns) {
        if (scene==Scene::Desktop || scene==Scene::Fullscreen) initialized=true;
        if (scene==Scene::Fullscreen) {
            if (!observed || !observed.pid) return false;
            leave_at=0;
            target=observed;
            return true;
        }
        // Transient focus loss does not tear down a known desktop. Do not
        // start desktop capture before the first primary scene is resolved.
        if (!target) return initialized;
        if (!current_full.has_value()) {
            leave_at=0;
            return false;
        }
        if (scene!=Scene::Desktop && *current_full) {
            leave_at=0;
            return true;
        }
        if (!leave_at) leave_at=ns+180'000'000;
        if (ns<leave_at) return *current_full;
        target={};
        leave_at=0;
        return true;
    }
};

// AC-023. Never substitute another source during a failed open, stale
// readback or retry. A different target bypasses the retry timer.
struct Retry {
    Target failed{};
    uint64_t retry_at=0;
    void pause(Target target,uint64_t ns) {
        failed=target;
        retry_at=ns+1'000'000'000;
    }
    bool waiting(Target target,uint64_t ns) const {
        return target==failed && ns<retry_at;
    }
};
} // namespace automatic
