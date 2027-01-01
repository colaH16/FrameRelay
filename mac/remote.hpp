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

// WASAPI uses 100 ns timestamps. At a generation boundary allow one
// rounding unit at the previous packet's end, but never a whole sample.
inline uint64_t next_audio_floor(uint64_t start, uint32_t frames) {
    const auto length = uint64_t(frames) * 1000000000 / sample_rate;
    const auto advance = length > 100 ? length - 100 : 0;
    return start > UINT64_MAX - advance ? UINT64_MAX : start + advance;
}

struct Remote {
    using Clock = std::chrono::steady_clock;
    // Protocol 8 audio_state values.
    enum Sound : uint32_t { Opening = 0, Ready = 1, Unavailable = 2, Unsupported = 3, CaptureError = 4 };
    // AC-177. Longer than the sender's 5 s limit, so its answer normally wins.
    static constexpr auto restart_limit = std::chrono::seconds(8);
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
    // The last explicit audio or video restart. Never repeated automatically.
    std::string restart_result;
    // A failure stays on display while the sender retries in the background.
    uint32_t sound = Opening;

    bool restarting() const { return pending.op=='U' || pending.op=='V'; }

    void disconnect() {
        if (pending.op=='A') result = "Save unconfirmed. Reading Windows settings on reconnect.";
        if (restarting()) {
            restart_result = name(pending.op) + " reconnect unconfirmed. The connection ended. Not sent again.";
            unconfirmed = true;
        } else if (!unconfirmed) {
            restart_result.clear();
        }
        pending = {};
        current = {};
        selection_only = false;
        protocol = 5;
        devices.clear();
        display.clear();
        playback.clear();
        serial = restart_id = restart_op = expired_id = 0;
        accepted = false;
        sound = Opening;
        ready_epoch = 0;
        mix_read = false;
        ++session;
    }

    void forget_results() {
        result.clear();
        restart_result.clear();
        unconfirmed = false;
    }

    // An op of zero means that no valid request can be made now.
    Request restart_request(bool audio) const {
        const Request q{audio ? uint32_t('U') : uint32_t('V'), serial + 1, current.revision, 0, 0};
        return !pending.id && valid_request(q, protocol) ? q : Request{};
    }

    // Call under the lock that also covered the send. The reader cannot see
    // an answer before this request is recorded.
    void restart_sent(const Request &q, Clock::time_point now) {
        pending = q;
        serial = restart_id = q.id;
        restart_op = q.op;
        sent = now;
        accepted = unconfirmed = false;
        restart_result = name(q.op) + " reconnect requested. Waiting for Windows.";
    }

    // The connection stays open. A late answer is still recognised by its id.
    bool expire_restart(Clock::time_point now) {
        if (!restarting() || now - sent < restart_limit) return false;
        expired_id = pending.id;
        restart_result = name(pending.op) + (accepted ?
            " reconnect accepted, but the result is unconfirmed after 8 seconds." :
            " reconnect unconfirmed. Windows did not answer within 8 seconds.");
        unconfirmed = true;
        pending = {};
        return true;
    }

    bool accept(const Report &r, bool &restart) {
        if (!valid_report(r, protocol)) return false;
        const bool v6 = protocol >= 6;
        if (r.result>=RestartAccepted) {
            if (!same_settings(r) || !accept_restart(r)) return false;
        } else if (r.id) {
            if (r.id!=pending.id || pending.op!=(r.result==Snapshot ? uint32_t('R') : uint32_t('A'))) return false;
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
                         cursors_changed ? "Saved on Windows. Check the system cursor status below." :
                                   "Saved on Windows. Capture continues without restarting.";
            } else if (r.result==Rejected) {
                result = "Rejected by Windows. Review current settings and try again.";
            } else {
                devices.clear();
                display.clear();
                playback.clear();
            }
            pending = {};
        } else if (current.revision && !same_settings(r)) {
            // Async device, capture and cursor status reports cannot change saved settings.
            return false;
        }
        if (!current.revision && result.starts_with("Save unconfirmed"))
            result = "Previous save unconfirmed. Current settings were read from Windows.";
        update_devices(r);
        current = r;
        return true;
    }

private:
    std::string display, playback;
    uint32_t restart_id = 0, restart_op = 0;
    uint32_t expired_id = 0; // Newest request given up on by expire_restart().
    bool accepted = false, unconfirmed = false;
    uint32_t ready_epoch = 0;
    bool mix_read = false; // A mix arrived after the last running loopback ended.

    static std::string name(uint32_t op) { return op=='U' ? "Audio" : "Video"; }

    bool same_settings(const Report &r) const {
        return current.revision==r.revision && current.mbps==r.mbps && current.fps==r.fps &&
               current.capture==r.capture && current.cursors==r.cursors;
    }

    static std::string outcome(uint32_t op, uint32_t code) {
        if (code==RestartUnconfirmed)
            return name(op) + " reconnect unconfirmed. No new media was confirmed before the deadline.";
        if (code==RestartFailed)
            return name(op) + " reconnect failed on Windows. You can try again.";
        return op=='U' ? "Audio reconnected. Windows reopened its default playback device." :
                         "Video reconnected. Windows restarted its video capture.";
    }

    // One optional acceptance, then one terminal answer. Anything else for a
    // live request is a protocol error. Answers to expired ids are harmless.
    bool accept_restart(const Report &r) {
        if (protocol<8 || !r.id || r.id>serial) return false;
        if (restarting() && r.id==pending.id) {
            if (r.result==RestartAccepted) {
                if (accepted) return false;
                accepted = true;
                restart_result = name(pending.op) + " reconnect accepted by Windows. Waiting for the result.";
                return true;
            }
            if (r.result!=RestartFailed && !accepted) return false;
            unconfirmed = r.result==RestartUnconfirmed;
            restart_result = outcome(pending.op, r.result);
            pending = {};
            return true;
        }
        if (r.id>expired_id) return false;
        // Never let an older answer replace the state of a newer request.
        if (r.id==restart_id && unconfirmed) {
            if (r.result==RestartAccepted) {
                restart_result = name(restart_op) + " reconnect accepted late. The result is unconfirmed.";
            } else {
                restart_result = outcome(restart_op, r.result) + " The answer arrived late.";
                unconfirmed = false;
            }
        }
        return true;
    }

    void update_devices(const Report &r) {
        // Protocol 8 can refresh one device alone. Keep the other label.
        if (r.display[0]) display = device_label(r.display);
        if (r.playback[0]) playback = device_label(r.playback);
        if (protocol>=8) {
            // Show the retry itself only until the first failure. Otherwise
            // each retry would rebuild the OBS form and move the user's focus.
            const bool recovering = sound > Ready;
            if (r.audio_state!=Opening || sound==Ready) sound = r.audio_state;
            if (r.audio_state==Ready && (r.audio_epoch!=ready_epoch || recovering)) {
                // AC-175. An equal channel count does not imply the same device.
                if ((recovering || (ready_epoch && !mix_read)) && !r.playback[0] && !playback.empty())
                    playback = "Reopened on Windows. Refresh to read the current mix.";
                ready_epoch = r.audio_epoch;
                mix_read = false;
            } else if (r.audio_state!=Ready && r.playback[0]) {
                mix_read = true;
            }
        }
        if (!display.empty() || !playback.empty())
            devices = "Primary display · " + (display.empty() ? "Unavailable" : display) +
                      "\nDefault playback device / Windows mix · " +
                      (playback.empty() ? "Unavailable" : playback);
    }
};
} // namespace fr
