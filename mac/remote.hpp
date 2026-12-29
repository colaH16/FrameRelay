// AC-014–017. Only the network worker consumes reports. The receiver mutex
// serializes requests from OBS with connection changes and acknowledgements.
#pragma once
#include "../common/control.hpp"
#include <chrono>
#include <string>

namespace fr {
// These values are labels only. Never forward them to OBS settings or logs.
inline std::string device_label(const char *text) {
    std::string out(text); // valid_report established a terminator.
    for (auto &c : out)
        if (static_cast<unsigned char>(c)<32 || c==127 || c=='<' || c=='>' || c=='&') c=' ';
    return out;
}

struct Remote {
    using Clock = std::chrono::steady_clock;
    uint64_t session = 0;
    // Negotiated control protocol for the current session. The default keeps
    // the two-argument accept() on protocol 5 semantics.
    int protocol = 5;
    bool selection_only = false;
    Report current{};
    Request pending{};
    uint32_t serial = 0;
    Clock::time_point sent{};
    std::string devices, result;

    void disconnect() {
        if (pending.op=='A') result = "Save unconfirmed. Reading Windows settings on reconnect.";
        pending = {};
        current = {};
        selection_only = false;
        protocol = 5;
        devices.clear();
        serial = 0;
        ++session;
    }

    bool accept(const Report &r, bool &restart) {
        if (!valid_report(r, protocol)) return false;
        const bool v6 = protocol >= 6;
        if (r.id) {
            if (r.id!=pending.id || (pending.op=='R')!=(r.result==Snapshot)) return false;
            if (r.result==Saved) {
                if (r.mbps!=pending.mbps || r.fps!=pending.fps) return false;
                if (v6 && r.capture!=pending.capture) return false;
                if (protocol>=7 && r.cursors!=pending.cursors) return false;
                const bool changed = r.mbps!=current.mbps || r.fps!=current.fps;
                const bool capture_changed = v6 && r.capture!=current.capture;
                const bool cursors_changed = protocol>=7 && r.cursors!=current.cursors;
                restart = changed && (!selection_only || r.width!=current.width || r.height!=current.height ||
                    restart_capture(r.width,r.height,current.fps,current.mbps,r.fps,r.mbps));
                result = !changed && !capture_changed && !cursors_changed ? "Saved on Windows. Settings unchanged." :
                         restart ? "Saved on Windows. Check live reception above." :
                         capture_changed ? "Saved on Windows. Capture mode is switching. Check live reception above." :
                         cursors_changed ? "Saved on Windows. Check the system cursor status above." :
                                   "Saved on Windows. Capture continues without restarting.";
            } else if (r.result==Rejected) {
                result = "Rejected by Windows. Review current settings and try again.";
            } else {
                devices.clear();
            }
            pending = {};
        } else if (current.revision && (current.revision!=r.revision ||
                   current.mbps!=r.mbps || current.fps!=r.fps ||
                   current.capture!=r.capture || current.cursors!=r.cursors)) {
            // Async device, capture and cursor status reports cannot change saved settings.
            return false;
        }
        if (!current.revision && result.starts_with("Save unconfirmed"))
            result = "Previous save unconfirmed. Current settings were read from Windows.";
        if (r.display[0] || r.playback[0]) {
            devices = "Primary display · " + (r.display[0] ? device_label(r.display) : "Unavailable") +
                      "\nDefault playback device / Windows mix · " +
                      (r.playback[0] ? device_label(r.playback) : "Unavailable");
        }
        current = r;
        return true;
    }
};
} // namespace fr
