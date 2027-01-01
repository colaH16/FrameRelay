// FrameRelay adapts xObsBeam's asynchronous media input model.
// Copyright (c) 2023-2024 YorVeX. See LICENSE-Beam.
#include "../common/handshake.hpp"
#include "remote.hpp"
#include "receive_trace.hpp"
#include "delivery.hpp"
#include "monitor.hpp"
#include "receiver_qos.hpp"
#include "output_activity.hpp"
#include "output_lock.hpp"
#include "../common/media_stats.hpp"
#include "../common/packed.hpp"
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <CoreFoundation/CoreFoundation.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

OBS_DECLARE_MODULE()

namespace {
using namespace std::chrono_literals;
using fr::rx::QoSState;

uint32_t address(const char *text)
{
    in_addr ip{};
    if (inet_pton(AF_INET, text, &ip) != 1) return 0;
    const auto host = ntohl(ip.s_addr);
    return fr::private_ip(host) ? host : 0;
}

// AC-123. OBS drafts may lack defaults. Only an absent user setting
// inherits the new port. An empty, malformed or wrong-type value fails closed.
std::string port_text(obs_data_t *settings)
{
    return obs_data_has_user_value(settings, "port") ?
        obs_data_get_string(settings, "port") : std::to_string(fr::port);
}

struct Endpoint {
    uint32_t local{}, sender{};
    uint16_t port{};
    bool operator==(const Endpoint &) const = default;
    bool valid() const
    {
        if (!fr::valid_port(port)) return false;
        if (local == INADDR_LOOPBACK || sender == INADDR_LOOPBACK) return local == sender;
        return local && sender && local != sender;
    }
};

// Re-evaluate the interface index on each retry, including after hot plug.
unsigned interface_for(Endpoint ep)
{
    ifaddrs *list = nullptr;
    if (getifaddrs(&list)) return 0;
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owner(list, freeifaddrs);
    for (auto *it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || !(it->ifa_flags & IFF_UP))
            continue;
        auto *addr = reinterpret_cast<sockaddr_in *>(it->ifa_addr);
        if (ntohl(addr->sin_addr.s_addr) != ep.local || !it->ifa_netmask) continue;
        auto *mask = reinterpret_cast<sockaddr_in *>(it->ifa_netmask);
        const auto subnet = ntohl(mask->sin_addr.s_addr);
        if (subnet && (ep.local & subnet) == (ep.sender & subnet))
            return if_nametoindex(it->ifa_name);
    }
    return 0;
}

int receive_buffer(int fd)
{
    int value = 0;
    socklen_t len = sizeof value;
    return !getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &value, &len) && len == sizeof value ? value : -1;
}

// AC-176. A video restart on a silent PC leaves no media at all for up to the
// sender's limit. Allow for it only while a request is pending. Best effort:
// on failure the normal five-second protection simply stays in place.
constexpr int read_timeout = 5, restart_read_timeout = 10;
void set_read_timeout(int fd, int seconds)
{
    timeval timeout{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
}

constexpr int large_receive_buffer = 8 * 1024 * 1024;

// Must run before connect, which negotiates the TCP window scale. Returns an
// empty string on success. A clamped size is accepted and shown as reduced.
std::string enlarge_receive_buffer(int fd)
{
    int wanted = large_receive_buffer;
#ifdef FR_TEST_FALLBACK
    if (std::getenv("FR_LARGE_REDUCED")) wanted /= 2; // Simulates a macOS clamp.
#endif
    const int before = receive_buffer(fd);
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &wanted, sizeof wanted))
        return "macOS rejected the 8 MiB receive buffer (" +
               std::generic_category().message(errno) + ").";
#ifdef FR_TEST_FALLBACK
    if (std::getenv("FR_LARGE_SOCKET_FAIL")) return "Simulated receive buffer failure.";
#endif
    const int actual = receive_buffer(fd);
    if (actual < 0) return "The receive buffer size could not be verified.";
    if (actual < wanted && actual <= before)
        return "The receive buffer stayed at " + std::to_string(actual) + " bytes.";
    return {};
}

const char *dial(int fd, Endpoint ep, unsigned index)
{
    int one = 1;
    timeval timeout{read_timeout, 0};
    if (setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &index, sizeof index) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout))
        return "Could not configure the dedicated socket.";

    sockaddr_in addr{};
    addr.sin_len = sizeof addr;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(ep.local);
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr))
        return "Could not bind the local address.";
    addr.sin_addr.s_addr = htonl(ep.sender);
    addr.sin_port = htons(ep.port);
    if (fcntl(fd, F_SETFL, O_NONBLOCK)) return "Could not configure the socket.";
    if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr)) {
        int error = errno;
        if (error == EINPROGRESS) {
            pollfd pfd{fd, POLLOUT, 0};
            socklen_t len = sizeof error;
            int ready = poll(&pfd, 1, 1000);
            if (!ready) return "Connection timed out. Check the sender address, port and LAN.";
            if (ready < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len))
                return "Connection interrupted.";
        }
        if (error == ECONNREFUSED) return "Connection refused. Check the Windows listening port.";
        if (error == EHOSTUNREACH || error == ENETUNREACH) return "Sender unreachable on this interface.";
        if (error) return "Connection failed. Check the sender and network.";
    }
    return fcntl(fd, F_SETFL, 0) == 0 ? nullptr : "Could not restore blocking reads.";
}

// AC-013. A v3 sender closes the socket on an unfamiliar greeting. Never
// interpret a partial identity, malformed response or timeout as legacy.
enum class Reply { Complete, Legacy, Invalid, Timeout };
Reply identify(int fd, int protocol, std::string &label, bool &selection_only)
{
    fr::Identity msg{};
    size_t used = 0;
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (used < msg.size()) {
        auto left = deadline - std::chrono::steady_clock::now();
        if (left <= 0s) return Reply::Timeout;
        pollfd wait{fd, POLLIN, 0};
        int rc = poll(&wait, 1, int(std::chrono::ceil<std::chrono::milliseconds>(left).count()));
        if (!rc) return Reply::Timeout;
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return Reply::Invalid;
        auto n = recv(fd, msg.data()+used, msg.size()-used, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (!used && (!n || (n < 0 && errno == ECONNRESET))) return Reply::Legacy;
        if (n <= 0) return Reply::Invalid;
        used += size_t(n);
    }
    std::string_view version, build;
    if (!fr::parse_identity(msg, version, build)) return Reply::Invalid;
    // Protocol 5 is unchanged. Build 7 still enforces a rolling limit.
    // Protocol 6 and later senders follow the same format-selection rule.
    selection_only = protocol >= 5 && (build == "local" ? version != "0.1.2" :
                                        build.size() > 1 || build[0] >= '8');
    label = "Windows Sender " + std::string(version) + " · Build " + std::string(build) + " · Protocol " + std::to_string(protocol);
    return Reply::Complete;
}

speaker_layout speakers(uint32_t channels)
{
    switch (channels) {
    case 2: return SPEAKERS_STEREO;
    case 6: return SPEAKERS_5POINT1;
    case 8: return SPEAKERS_7POINT1;
    default: return SPEAKERS_UNKNOWN;
    }
}

const char *audio_description(uint32_t channels)
{
    switch (channels) {
    case 2: return "Stereo 2.0, 48 kHz";
    case 6: return "5.1, 48 kHz";
    case 8: return "7.1, 48 kHz";
    default: return "No audio (unavailable or unsupported)";
    }
}

// AC-174. Why a protocol 8 sender currently has no audio to send.
const char *audio_reason(uint32_t state)
{
    switch (state) {
    case fr::Remote::Opening: return "Windows is opening its default playback device.";
    case fr::Remote::Unavailable: return "Windows has no default playback device. Retrying automatically.";
    case fr::Remote::Unsupported: return "Windows mix not supported. Use 48 kHz stereo, 5.1 or 7.1. Retrying automatically.";
    case fr::Remote::CaptureError: return "Windows audio capture failed. Retrying automatically.";
    default: return "";
    }
}

struct Output {
    video_colorspace color = VIDEO_CS_DEFAULT;
    bool high_depth = false;
    speaker_layout layout = SPEAKERS_UNKNOWN;
    uint32_t rate = 0;
    bool operator==(const Output &) const = default;
};

Output current_output()
{
    obs_video_info vi{};
    obs_audio_info ai{};
    obs_get_video_info(&vi);
    obs_get_audio_info(&ai);
    bool high_depth = vi.output_format == VIDEO_FORMAT_P010 || vi.output_format == VIDEO_FORMAT_I010 ||
        vi.output_format == VIDEO_FORMAT_I210 || vi.output_format == VIDEO_FORMAT_I412 ||
        vi.output_format == VIDEO_FORMAT_P216 || vi.output_format == VIDEO_FORMAT_P416 ||
        vi.output_format == VIDEO_FORMAT_V210 || vi.output_format == VIDEO_FORMAT_R10L ||
        vi.output_format == VIDEO_FORMAT_YA2L;
    return {vi.colorspace, high_depth, ai.speakers, ai.samples_per_sec};
}

// Each sample represents a completed monotonic second, including idle ones.
// The minimum ten-second rate slides forward by one second at a time.
struct SpeedStats {
    static constexpr unsigned duration = 180;
    std::array<uint64_t, 10> recent{};
    uint64_t total = 0, rolling = 0, low1 = UINT64_MAX, low10 = UINT64_MAX;
    unsigned elapsed = 0;

    void add(uint64_t bytes)
    {
        auto &oldest = recent[elapsed % recent.size()];
        rolling -= oldest;
        rolling += bytes;
        oldest = bytes;
        total += bytes;
        low1 = std::min(low1, bytes);
        if (++elapsed >= recent.size()) low10 = std::min(low10, rolling);
    }

    std::string summary() const
    {
        char text[256], ten[40] = "pending";
        if (elapsed >= recent.size()) std::snprintf(ten, sizeof ten, "%.2f Mbps", low10 * 8e-7);
        std::snprintf(text, sizeof text,
            "%s (%u/%u s)  Average %.2f Mbps, lowest 1 s %.2f Mbps, lowest 10 s %s",
            elapsed == duration ? "Complete" : "Running", elapsed, duration,
            total * 8e-6 / elapsed, low1 * 8e-6, ten);
        return text;
    }
};

// OBS recreates every widget on update_properties. Pause that signal while
// an endpoint edit is pending, without pausing counters or using drafts.
// Properties can outlive the source, so the guard owns no Receiver pointer.
struct Edits {
    std::atomic_uint pending{0};
    std::atomic<uint64_t> epoch{0};
};

struct EditGuard {
    std::shared_ptr<Edits> edits;
    std::string local, sender, port;
    bool dirty = false, trace_available = false, switch_available = false, requested_split = false;
    bool requested_qos = false, requested_large = false;
    uint64_t session = 0;
    // AC-097. A confirmation belongs to this dialog and this connection.
    uint64_t armed_epoch = 0;
    std::chrono::steady_clock::time_point deadline{};
    fr::Report saved{};
    int protocol = 5;
    uint32_t mbps = 0, fps = 0;
    bool capture = false; // Draft only. Committed with the explicit save button.
    uint32_t cursors = 0;
    bool editing = false, initialized = false, enabled = false, endpoint_edit = false;
    bool reconnect_available = false;
    std::string reconnect_text{};

    void hold(bool pending)
    {
        if (pending == dirty) return;
        if (pending) {
            ++edits->pending;
            ++edits->epoch;
            deadline = {};
        } else {
            --edits->pending;
        }
        dirty = pending;
    }
    ~EditGuard() { hold(false); }

    void protect_controls(obs_properties_t *props)
    {
        hold(endpoint_edit || editing);
        // Cancel and Stop stay available even during an endpoint edit.
        if (auto *confirm = obs_properties_get(props, "speed_confirm")) {
            obs_property_set_enabled(obs_properties_get(props, "speed"), enabled && !dirty);
            if (dirty) obs_property_set_enabled(confirm, false);
        }
        // AC-175/177. A result would rebuild this form, so finish edits first.
        for (auto key : {"reconnect_audio", "reconnect_video"})
            if (auto *p = obs_properties_get(props, key))
                obs_property_set_enabled(p, reconnect_available && !dirty);
        if (auto *p = obs_properties_get(props, "reconnect_status"))
            obs_property_set_description(p, reconnect_available && dirty ?
                "Save or discard your edits before reconnecting audio or video." : reconnect_text.c_str());
        if (auto *p = obs_properties_get(props, "rx_start"))
            obs_property_set_enabled(p, !dirty && trace_available);
        if (auto *p = obs_properties_get(props, "rx_switch"))
            obs_property_set_enabled(p, switch_available && !dirty);
        for (auto key : {"rx_qos_switch", "rx_large_switch"})
            if (auto *p = obs_properties_get(props, key))
                obs_property_set_enabled(p, requested_split && switch_available && !dirty);
    }

    void buttons(obs_properties_t *props)
    {
        protect_controls(props);
        auto *button = obs_properties_get(props, "remote_edit");
        obs_property_set_description(button, editing ? "Discard Windows edits" : "Edit Windows settings");
        obs_property_set_enabled(button, enabled && !endpoint_edit);
        for (auto key : {"remote_mbps", "remote_fps", "remote_preview", "remote_warning", "remote_apply"})
            obs_property_set_visible(obs_properties_get(props, key), editing);
        for (auto key : {"remote_capture", "remote_capture_warning"})
            if (auto *p = obs_properties_get(props, key)) obs_property_set_visible(p, editing && protocol >= 6);
        for (auto key : {"remote_cursor_dxgi", "remote_cursor_wgc", "remote_cursor_warning"})
            if (auto *p = obs_properties_get(props, key)) obs_property_set_visible(p, editing && protocol >= 7);
        obs_property_set_enabled(obs_properties_get(props, "remote_apply"),
            enabled && editing && !endpoint_edit && fr::choose(saved.width, saved.height, fps, mbps) != fr::None);
        obs_property_set_enabled(obs_properties_get(props, "remote_refresh"), enabled && !dirty);
    }

    static bool changed(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
    {
        auto &e = *static_cast<EditGuard *>(data);
        const bool before = e.endpoint_edit;
        e.endpoint_edit = e.local != obs_data_get_string(settings, "local") ||
                          e.sender != obs_data_get_string(settings, "sender") ||
                          e.port != port_text(settings);
        if (!e.saved.revision) {
            e.protect_controls(props);
            return false;
        }
        // OBS applies source settings once while constructing each dialog.
        // Discard restored drafts. Only the sender supplies the initial values.
        if (!e.initialized) {
            e.initialized = true;
            obs_data_unset_user_value(settings, "remote_mbps");
            obs_data_unset_user_value(settings, "remote_fps");
            obs_data_unset_user_value(settings, "remote_capture");
            obs_data_unset_user_value(settings, "remote_cursor_dxgi");
            obs_data_unset_user_value(settings, "remote_cursor_wgc");
            if (e.protocol >= 7) {
                obs_data_set_default_bool(settings, "remote_cursor_dxgi", (e.saved.cursors & 1u) != 0);
                obs_data_set_default_bool(settings, "remote_cursor_wgc", (e.saved.cursors & 2u) != 0);
            }
            obs_data_set_default_int(settings, "remote_mbps", e.saved.mbps);
            obs_data_set_default_int(settings, "remote_fps", e.saved.fps);
            obs_data_set_default_bool(settings, "remote_capture", e.protocol >= 6 && e.saved.capture == 2);
        }
        e.capture = e.protocol >= 6 && obs_data_get_bool(settings, "remote_capture");
        if (e.protocol >= 7) {
            // A partial draft must preserve both Windows preferences when editing only rates.
            auto flag = [&](const char *key, uint32_t bit) {
                return obs_data_has_user_value(settings, key) ?
                    (obs_data_get_bool(settings, key) ? bit : 0u) : e.saved.cursors & bit;
            };
            e.cursors = flag("remote_cursor_dxgi", 1u) | flag("remote_cursor_wgc", 2u);
        }
        auto predict = [&] { return fr::choose(e.saved.width, e.saved.height, e.fps, e.mbps); };
        const auto old = predict();
        const auto limit = obs_data_get_int(settings, "remote_mbps");
        const auto target = obs_data_get_int(settings, "remote_fps");
        e.mbps = limit >= 1 && limit <= 100000 ? uint32_t(limit) : 0;
        e.fps = target >= 1 && target <= 240 ? uint32_t(target) : 0;
        e.buttons(props);
        auto kind = predict();
        const char *preview = kind == fr::Video ? "Expected 4:2:2 (v210)" :
                              kind == fr::Packed ? "Expected 4:2:0 (P010)" :
                              "Does not fit. Increase Mbps or lower the target FPS.";
        obs_property_set_description(obs_properties_get(props, "remote_preview"),
            e.endpoint_edit ? "Finish editing the addresses and port first." : preview);
        return before != e.endpoint_edit || old != kind;
    }
};

// Distinguish this module from other loaded builds with the same input ID.
char receiver_type;
std::atomic<uint64_t> next_instance{1};

class Receiver {
    const uint64_t instance = next_instance.fetch_add(1, std::memory_order_relaxed);
    obs_source_t *source;
    std::mutex lock;
    std::condition_variable changed;
    Endpoint ep;
    std::string applied_local, applied_sender, applied_port;
    bool shown = false, active = false, exiting = false, refresh = false;
    Output output;
    uint32_t input_profile = 0;
    std::string status;
    enum class Phase { Offline, Receiving, Blocked, Requested, Running, Finished };
    Phase phase = Phase::Offline;
    using Clock = std::chrono::steady_clock;
    Clock::time_point requested{}, window{};
    fr::MediaStats media;
    fr::Remote remote;
    bool force_refresh = false;
    std::string sender_label, last_error;
    const std::shared_ptr<Edits> edits = std::make_shared<Edits>();
    uint64_t reconnects = 0;
    bool connected_once = false;
    uint32_t target_fps = 0;

    void clear_media_locked()
    {
        media.reset();
        window = {};
        target_fps = 0;
    }
    std::string speed_result = "No speed test yet.";
    uint64_t generation = 0;
    int socket_fd = -1;
    fr::rx::Writer trace;
    bool traced = false, trace_busy = false, trace_active = false, trace_failed = false;
    // AC-047. Every instance requests Split, raised priority and large buffers
    // before its first connection. Manual changes and fallbacks belong to this
    // instance, never its settings, and nothing turns an option back on by itself.
    bool want_split = true, using_split = false;
    std::string split_error;
    bool want_qos = true;
    uint64_t retired_readers = 0;
    QoSState qos_state = QoSState::Idle;
    // Socket buffer and FIFO change together. Never saved in settings.
    bool want_large = true, large_active = false;
    int large_actual = 0;
    std::string large_failure; // Current session only, consumed by run().
    std::string large_error;   // Shown until the next explicit change.
    fr::rx::DeliveryStats delivery;
    std::thread worker;

    bool testing_locked() const
    {
        return phase == Phase::Requested || phase == Phase::Running;
    }

    // Media must be flowing, so the sender has a capture loop to act on.
    bool reconnect_available_locked() const
    {
        return remote.protocol >= 8 && remote.current.revision && !remote.pending.id &&
               phase == Phase::Receiving && shown && active && socket_fd >= 0 &&
               !edits->pending.load() && !delivery.failed;
    }

    std::string reconnect_text_locked() const
    {
        if (remote.restarting()) return remote.restart_result;
        std::string hint;
        if (sender_label.empty()) hint = "Reconnect is available after Windows connects.";
        else if (remote.protocol < 8)
            hint = "Separate audio and video reconnect needs Windows Sender build 45 or later.";
        else if (testing_locked()) hint = "Reconnect is unavailable during the speed test.";
        else if (remote.pending.id) hint = "Waiting for the Windows settings request to finish.";
        else if (edits->pending.load()) hint = "Save or discard your edits before reconnecting audio or video.";
        else if (!reconnect_available_locked()) hint = "Reconnect is available while media is being received.";
        else hint = "Each button restarts only that capture on Windows. It can leave a short gap, including in recordings.";
        return remote.restart_result.empty() ? hint : remote.restart_result + "\n" + hint;
    }

    bool speed_available_locked() const
    {
        return !remote.pending.id && (phase == Phase::Receiving || phase == Phase::Blocked);
    }

    void disconnected_locked()
    {
        if (phase != Phase::Offline || using_split || !sender_label.empty() || remote.current.revision ||
            remote.pending.id || large_active || large_actual) refresh = true;
        if (testing_locked()) speed_result = "Incomplete. Test interrupted.";
        phase = Phase::Offline;
        if (qos_state == QoSState::Raised || qos_state == QoSState::AlreadyHigh)
            qos_state = QoSState::Idle;
        large_active = false;
        large_actual = 0;
        clear_media_locked();
        sender_label.clear();
        if (remote.current.revision) force_refresh = true;
        remote.disconnect();
    }

    // Only the worker closes the descriptor. Stop commands invalidate any
    // pending connection and interrupt blocking reads without joining on tick.
    void reset_locked()
    {
        delivery.cancel = true;
        ++generation;
        if (socket_fd >= 0) shutdown(socket_fd, SHUT_RDWR);
        disconnected_locked();
        refresh = true;
        status.clear();
        changed.notify_one();
    }

    void report_locked(const std::string &message)
    {
        if (status == message) return;
        status = message;
        refresh = true;
        blog(LOG_INFO, "[FrameRelay] %s", status.c_str());
    }

    std::string measure(int fd, uint64_t session)
    {
        {
            std::lock_guard guard(lock);
            if (generation != session || phase != Phase::Requested)
                return "Unexpected speed test. Connection closed.";
            phase = Phase::Running;
            speed_result = "Running (0/180 s)";
            report_locked("Media paused for speed test.");
        }
        obs_source_output_video(source, nullptr);
        fr::rx::MediaBuffer<uint8_t> buffer;
        buffer.resize(1024 * 1024);
        SpeedStats stats;
        uint64_t bytes = 0;
        auto boundary = Clock::now() + 1s;
        for (;;) {
            // Use nonblocking reads and only poll if the receive buffer drains.
            // A quiet connection must still advance the one-second windows.
            auto n = recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                return "Speed test connection lost. Retrying.";
            const auto now = Clock::now();
            while (now >= boundary) {
                stats.add(bytes);
                bytes = 0;
                boundary += 1s;
                std::lock_guard guard(lock);
                if (generation != session) return {};
                if (stats.elapsed == stats.duration && !stats.total)
                    return "Speed test received no data. Retrying.";
                speed_result = stats.summary();
                if (stats.elapsed == stats.duration) {
                    phase = Phase::Finished;
                    refresh = true;
                    blog(LOG_INFO, "[FrameRelay] %s", speed_result.c_str());
                    return "Speed test complete. Reconnecting.";
                }
            }
            if (n > 0) {
                bytes += n;
            } else {
                pollfd wait{fd, POLLIN, 0};
                auto ms = std::chrono::ceil<std::chrono::milliseconds>(boundary - now);
                if (poll(&wait, 1, static_cast<int>(ms.count())) < 0 && errno != EINTR)
                    return "Speed test interrupted. Retrying.";
            }
        }
    }

#ifdef FR_TEST_FALLBACK
    struct TestQoS : fr::rx::ThreadQoS {
        static bool set(fr::rx::QoSValue v) noexcept {
            const bool raising = v.cls == QOS_CLASS_USER_INITIATED && v.relative == 0;
            if (std::getenv(raising ? "FR_QOS_APPLY_FAIL" : "FR_QOS_RESTORE_FAIL")) return false;
            return ThreadQoS::set(v);
        }
    };
#endif

    // AC-065/066. Construct after Delivery, release before draining, control
    // handling, or worker teardown. A failed restore retires this reader.
    struct MediaPriority {
#ifdef FR_TEST_FALLBACK
        fr::rx::ScopedQoS<TestQoS> scope;
#else
        fr::rx::ReceiverQoS scope;
#endif
        QoSState &state;
        bool requested;
        bool reading = false;

        bool transition(bool media) noexcept
        {
            if (!requested || media == reading) return true;
            reading = media;
            if (media && state == QoSState::Idle)
                state = scope.enter();
            else if (!media && state == QoSState::Raised)
                state = scope.leave() ? QoSState::Idle : QoSState::RestoreFailed;
            return state != QoSState::RestoreFailed;
        }

        ~MediaPriority() { transition(false); }
    };

    // A replaced session must not cancel a newer request, and an existing
    // Split stall keeps its own fallback to Inline.
    std::string fail_large(uint64_t session, std::string reason)
    {
        std::lock_guard guard(lock);
        if (generation == session && !delivery.failed) large_failure = reason;
        return reason;
    }

    std::string receive(int fd, uint64_t session, int protocol, fr::rx::Cursor &cursor,
                        bool split, bool raise, QoSState &state, bool large)
    {
        using fr::rx::read_all;
        obs_source_frame video{};
        obs_source_audio audio{};
        audio.samples_per_sec = fr::sample_rate;
        audio.format = AUDIO_FORMAT_FLOAT;
        fr::rx::MediaBuffer<uint8_t> inline_data;
        fr::rx::MediaBuffer<uint16_t> p010;
        uint32_t fps = 0;
        uint32_t last_profile = UINT32_MAX;
        // AC-176. The reader changes these only after draining the delivery
        // worker, so both sides see one audio generation at a time.
        bool audio_open = true;
        uint32_t audio_epoch = 0;
        uint64_t last_audio = 0, audio_floor = 0;
        bool first = true;
        // Only one execution context owns OBS delivery and conversion at a time.
        // In B, every control/format boundary waits for prior deliveries.
        auto deliver = [&](const fr::Header &header, fr::rx::MediaBuffer<uint8_t> &data,
                           fr::rx::Row *row) -> const char * {
            if (delivery.cancel) return "Inactive";
            // AC-176. Drop sound that belongs to a closed device or overlaps
            // the previous one. The packet stays in the trace, without OBS times.
            if (header.type == fr::Audio && (!audio_open || header.timestamp < audio_floor))
                return nullptr;
            const bool hdr = fr::is_hdr(header.profile);
            const auto channels = fr::channel_count(header.profile);
            const bool picture = header.type == fr::Video || header.type == fr::Packed;
            const bool packed = header.type == fr::Packed;
            const auto format = packed ? VIDEO_FORMAT_P010 : VIDEO_FORMAT_V210;
            const auto trc = hdr ? VIDEO_TRC_PQ : VIDEO_TRC_SRGB;
            const bool changed_video = picture && (video.width != header.width ||
                video.height != header.height || video.format != format ||
                video.trc != trc || fps != header.fps);
            if (changed_video) {
                video.width = header.width;
                video.height = header.height;
                video.format = format;
                video.trc = trc;
                fps = header.fps;
                if (!video_format_get_parameters_for_format(hdr ? VIDEO_CS_2100_PQ : VIDEO_CS_709,
                        VIDEO_RANGE_PARTIAL, format, video.color_matrix,
                        video.color_range_min, video.color_range_max))
                    return "Color parameters unavailable.";
            }
            if (changed_video || header.profile != last_profile) {
                last_profile = header.profile;
                fr::rx::MeasuredLock guard(lock, row);
                if (generation != session) return "Inactive";
                if (!testing_locked()) {
                    phase = Phase::Receiving;
                    input_profile = header.profile;
                    std::string message = "Receiving ";
                    if (fps) {
                        message += std::to_string(video.width) + "x" + std::to_string(video.height) +
                            " target " + std::to_string(fps) + " fps ";
                        message += video.format == VIDEO_FORMAT_P010 ? "4:2:0 (P010) " : "4:2:2 (v210) ";
                    }
                    message += hdr ? "10-bit HDR PQ, " : "10-bit SDR Rec.709, ";
                    report_locked(message + audio_description(channels));
                }
            }
            // libobs copies both planes synchronously. Keep both timestamps
            // on the same sender clock so packet arrival jitter cannot skew A/V.
            if (picture) {
                if (packed) {
                    const auto begin = row ? fr::rx::now() : 0;
                    fr::unpack(data.data(), video.width, video.height, p010);
                    if (row) row->convert = fr::rx::now() - begin;
                    size_t pixels = size_t(video.width) * video.height;
                    if (p010.size() < pixels + pixels / 2) return "Invalid packed video.";
                    video.data[0] = reinterpret_cast<uint8_t *>(p010.data());
                    video.data[1] = reinterpret_cast<uint8_t *>(p010.data() + pixels);
                    video.linesize[0] = video.linesize[1] = video.width * 2;
                } else {
                    video.data[0] = data.data();
                    video.data[1] = nullptr;
                    video.linesize[0] = fr::stride(header.width);
                    video.linesize[1] = 0;
                }
                video.timestamp = header.timestamp;
                if (delivery.cancel || delivery.failed) return "Inactive";
                if (row) row->obs_begin = fr::rx::now();
                obs_source_output_video(source, &video);
                if (row) row->obs_end = fr::rx::now();
            } else {
                audio.speakers = speakers(channels);
                if (audio.speakers == SPEAKERS_UNKNOWN ||
                    header.size != uint64_t(header.frames) * channels * sizeof(float))
                    return "Invalid PCM payload.";
                audio.data[0] = data.data();
                audio.frames = header.frames;
                audio.timestamp = header.timestamp;
                if (delivery.cancel || delivery.failed) return "Inactive";
                if (row) row->obs_begin = fr::rx::now();
                obs_source_output_audio(source, &audio);
                if (row) row->obs_end = fr::rx::now();
                last_audio = fr::next_audio_floor(header.timestamp, header.frames);
                audio_floor = 0;
            }
            return nullptr;
        };
        // Destroy (and join) this session before its captured state or fd.
        std::unique_ptr<fr::rx::Delivery> pipe;
        if (split) {
#ifdef FR_TEST_FALLBACK
            if (std::getenv("FR_FAIL_SETUP")) throw std::bad_alloc();
#endif
            pipe = std::make_unique<fr::rx::Delivery>(delivery,
                [&](fr::rx::Packet &p) {
                    bool ok = false;
                    try {
                        ok = !deliver(p.header, p.bytes, p.token ? &p.row : nullptr);
                    } catch (const std::bad_alloc &) {
                        if (!large) throw;
                        fail_large(session, "Media buffer unavailable for conversion.");
                    }
#ifdef FR_TEST_FALLBACK
                    if (std::getenv("FR_FAIL_RUNTIME") || (raise && std::getenv("FR_QOS_STALL")) ||
                        (large && std::getenv("FR_LARGE_STALL")))
                        std::this_thread::sleep_for(1100ms);
#endif
                    return ok;
                },
                [&](fr::rx::Packet &p) { trace.push(p.token, p.row); },
                [fd] { shutdown(fd, SHUT_RDWR); }, fr::rx::Delivery::timeout,
                large ? fr::rx::large_depth : fr::rx::normal_depth);
#ifdef FR_TEST_FALLBACK
            if (large && std::getenv("FR_LARGE_SETUP_FAIL")) throw std::bad_alloc();
#endif
            std::lock_guard guard(lock);
            if (session != generation) return {};
            using_split = true;
            large_active = large;
            refresh = true;
        }
        MediaPriority priority{{}, state, raise && state != QoSState::RestoreFailed};
        fr::Header last_picture{};
        uint32_t profile = 0;
        bool finish_gap = false;
        for (;;) {
            fr::Header header{};
            auto *row = cursor.begin();
            const fr::rx::ProbeGate gate{&trace, cursor.token()};
            if (row) {
                row->split = split;
                row->large = large;
            }
            if (finish_gap) {
                pipe->header_started(row ? row->header.start : fr::rx::now());
                finish_gap = false;
            }
            if (!read_all(fd, &header, sizeof header, row ? &row->header : nullptr, gate))
                return first ? "No media header. Check sender compatibility." : "Connection lost. Retrying.";
            const bool control = protocol >= 5 && fr::valid_control(header, protocol);
            if (!control && !fr::valid(header)) return "Invalid media header. Connection closed.";
            const bool sound = header.type == fr::Audio;
            const bool picture = header.type == fr::Video || header.type == fr::Packed;
            const bool media_packet = !control && (sound || picture);
            if (priority.requested && priority.reading != media_packet) {
                if (!priority.transition(media_packet)) return "Receiver QoS restore failed.";
                std::lock_guard guard(lock);
                if (generation != session) return {};
                qos_state = state;
                refresh = true;
            }
            if (row) {
                row->qos_requested = raise;
                row->qos_state = static_cast<uint8_t>(state);
            }
            if (control) {
                // Earlier protocols omit trailing fields. Keep the omitted bytes zero.
                fr::Report report{};
                if (!read_all(fd, &report, fr::report_size(protocol))) return "Incomplete Windows report.";
                if (pipe && !pipe->drain(row ? cursor.token() : 0)) return {};
                bool restart = false, clear_picture = false;
                {
                    std::lock_guard guard(lock);
                    if (generation != session) return {};
                    const auto previous_revision = remote.current.revision;
                    const auto previous_mode = remote.current.active;
                    const auto previous_cursor = remote.current.cursor_status;
                    const bool dimensions_changed = remote.current.width != report.width ||
                                                    remote.current.height != report.height;
                    const auto previous_devices = remote.devices;
                    const auto previous_sound = remote.sound;
                    const bool was_restarting = remote.restarting();
                    clear_picture = remote.pending.op == 'V' && report.id == remote.pending.id &&
                                    report.result == fr::RestartAccepted;
                    if (!remote.accept(report, restart)) return "Invalid Windows report.";
                    if (was_restarting && !remote.restarting()) set_read_timeout(fd, read_timeout);
                    if (previous_sound != remote.sound) refresh = true;
                    if (restart || previous_revision != report.revision || previous_mode != report.active)
                        cursor.boundary();
                    if (report.id || previous_revision != report.revision || previous_mode != report.active ||
                        previous_cursor != report.cursor_status || dimensions_changed || previous_devices != remote.devices)
                        refresh = true;
                    if (restart) {
                        clear_media_locked();
                        phase = Phase::Offline;
                        report_locked("Waiting for media with the new settings.");
                    }
                }
                if (protocol >= 8) {
                    // Epoch 0 means that the sender has not reported a device yet.
                    audio_open = !report.audio_epoch || report.audio_state == fr::Remote::Ready;
                    if (audio_epoch != report.audio_epoch) {
                        audio_epoch = report.audio_epoch;
                        audio_floor = last_audio;
                    }
                }
                // Empty the OBS picture cache on acceptance, after draining the
                // previous driver. Keep the sender clock and audio stream live.
                if (clear_picture) obs_source_output_video(source, nullptr);
                if (restart) {
                    fps = 0;
                    last_profile = UINT32_MAX;
                    obs_source_output_video(source, nullptr);
                }
                continue;
            }
            const bool new_format = picture && (last_picture.type != header.type ||
                last_picture.width != header.width || last_picture.height != header.height ||
                last_picture.fps != header.fps);
            if (pipe && (!media_packet || new_format || profile != header.profile) &&
                !pipe->drain(row ? cursor.token() : 0)) return {};
            if (header.type == fr::Speed) return measure(fd, session);
            if (picture) last_picture = header;
            profile = header.profile;
            fr::rx::Packet *slot = nullptr;
            if (pipe && media_packet) {
                slot = pipe->acquire(header, row);
                if (!slot) return {};
            }
            auto &data = slot ? slot->bytes : inline_data;
            if (data.size() < header.size) {
                const auto start = row ? fr::rx::now() : 0;
                data.resize(header.size);
                if (row) row->grow = fr::rx::now() - start;
            }
            if (row && !gate.open()) row = nullptr;
            if (row && picture) {
                row->body.video = true;
                row->body.detail = arc4random_uniform(8) == 0;
            }
            if (!read_all(fd, data.data(), header.size, row ? &row->body : nullptr, gate))
                return "Incomplete packet. Retrying.";
            if (row && !gate.open()) row = nullptr;
            if (header.type == fr::Blocked || header.type == fr::Error)
                cursor.boundary();
            else if (row)
                cursor.complete(header, fd);
            {
                fr::rx::MeasuredLock guard(lock, row);
                if (generation != session) {
                    if (slot) ++delivery.discarded;
                    return {};
                }
                if (first) {
                    first = false;
                    if (header.type != fr::Error) {
                        if (connected_once) ++reconnects;
                        connected_once = true;
                    }
                }
                if (!testing_locked() && header.type != fr::Error && header.type != fr::Blocked) {
                    if (window == Clock::time_point{}) window = Clock::now();
                    const bool video_packet = header.type == fr::Video || header.type == fr::Packed;
                    if (video_packet) target_fps = header.fps;
                    media.add(video_packet, header.sequence, sizeof header + header.size);
                }
                if (phase == Phase::Requested && Clock::now() - requested > 5s) {
                    if (slot) ++delivery.discarded;
                    return "Speed test not acknowledged. Reconnecting.";
                }
            }
            if (header.type == fr::Error || header.type == fr::Blocked) {
                std::string code(reinterpret_cast<const char *>(data.data()), header.size);
                for (char &c : code)
                    if (c < 32 || c > 126 || c == '<' || c == '>' || c == '&') c = '?';
                if (header.type == fr::Error) return "Sender error: " + code;
                // Unsupported formats pause media but keep the control channel
                // open. Repeated notices can cross a pending test request.
                if (fps) {
                    obs_source_output_video(source, nullptr);
                    fps = 0;
                }
                std::lock_guard guard(lock);
                if (generation != session) return {};
                if (!testing_locked()) {
                    clear_media_locked();
                    phase = Phase::Blocked;
                    report_locked("Connected. Media blocked: " + code);
                }
                continue;
            }
            if (pipe) {
                const auto token = row ? cursor.token() : 0;
                if (!pipe->submit(*slot, row, token)) {
                    // Leave the final cancelled row on the reader. Its boundary()
                    // runs only after the single delivery producer has joined.
                    if (row) row->backpressure = slot->row.backpressure;
                    return {};
                }
                cursor.detach();
                finish_gap = token != 0;
            } else {
                if (auto err = deliver(header, data, row)) return err;
                if (row) row->delivered = 1;
            }
        }
    }

    // Called without the state lock. Only the worker owns and closes fd.
    std::string start_session(int fd, Endpoint target, uint64_t session, int protocol, bool &fallback, fr::rx::Cursor &cursor)
    {
        if (fd < 0) return "Socket creation failed.";
        const auto index = interface_for(target);
        if (!index) return "Check local interface and sender subnet.";
        bool large;
        {
            // Every change starts a new generation, so this stays valid below.
            std::lock_guard guard(lock);
            if (session != generation) return {};
            large = want_split && want_large;
        }
        if (large)
            if (auto reason = enlarge_receive_buffer(fd); !reason.empty())
                return fail_large(session, std::move(reason));
        if (auto error = dial(fd, target, index)) return error;
        // TCP can round the size while connecting. Show the final value.
        const int actual = large ? receive_buffer(fd) : 0;
        if (actual < 0) return fail_large(session, "The connected receive buffer size could not be verified.");
        {
            std::lock_guard guard(lock);
            if (session != generation) return {};
            large_actual = actual;
        }

        constexpr size_t length = sizeof(fr::hello)-1;
        const char *greeting = protocol == 8 ? fr::hello8 :
                               protocol == 7 ? fr::hello7 : protocol == 6 ? fr::hello6 :
                               protocol == 5 ? fr::hello5 :
                               protocol == 4 ? fr::hello4 : fr::hello;
        if (send(fd, greeting, length, 0) != length)
            return "Could not send the protocol greeting.";

        std::string label = "Windows Sender version unavailable · Protocol 3";
        bool selection_only = false;
        if (protocol >= 4) {
            switch (identify(fd, protocol, label, selection_only)) {
            case Reply::Legacy:
                fallback = true;
                return {};
            case Reply::Timeout: return "Sender version timed out.";
            case Reply::Invalid: return "Invalid or incomplete sender version.";
            case Reply::Complete: break;
            }
        }
        {
            std::lock_guard guard(lock);
            if (session != generation) return {};
            remote.selection_only = selection_only;
            remote.protocol = protocol;
            sender_label = std::move(label);
            status.clear();
            refresh = true;
        }
        bool split, raise;
        QoSState state;
        {
            std::lock_guard guard(lock);
            if (session != generation) return {};
            split = want_split;
            raise = split && want_qos;
            state = raise ? qos_state : QoSState::Idle;
            delivery.cancel = false;
            delivery.failed = false;
        }
        try {
            if (!split) return receive(fd, session, protocol, cursor, false, false, state, false);
            // Both Split arms have the same lifetime. The connection owner
            // waits without the state lock. Only the reader consumes packets.
            const bool retired_before = state == QoSState::RestoreFailed;
            std::string result;
            std::exception_ptr error;
            std::thread reader([&] {
                try {
                    fr::rx::Cursor local(trace); // Thread identity changes on reconnect.
                    result = receive(fd, session, protocol, local, true, raise, state, large);
                } catch (...) {
                    error = std::current_exception();
                }
            });
            reader.join();
            if (!retired_before && state == QoSState::RestoreFailed) {
                std::lock_guard guard(lock);
                ++retired_readers;
                if (want_qos) qos_state = state; // Latch until explicitly toggled.
                refresh = true;
            }
            if (error) std::rethrow_exception(error);
            return result;
        } catch (const std::system_error &) {
            if (large && !delivery.failed) return fail_large(session, "Could not start delivery worker.");
            if (split) delivery.failed = true;
            return "Could not start delivery worker.";
        } catch (const std::bad_alloc &) {
            if (large && !delivery.failed) return fail_large(session, "Media buffer unavailable.");
            if (split) delivery.failed = true;
            return "Media buffer unavailable.";
        }
    }

    void run()
    {
        fr::rx::Cursor cursor(trace);
        std::unique_lock guard(lock);
        while (true) {
            changed.wait(guard, [&] { return exiting || (shown && active && ep.valid()); });
            if (exiting) return;
            const auto session = generation;
            const auto target = ep;
            std::string result;
            int protocol = 8; // Try 7, 6, 5, 4 and 3 only on a legacy close.
            for (;;) {
                const int fd = socket_fd = socket(AF_INET, SOCK_STREAM, 0);
                guard.unlock();
                bool fallback = false;
                try {
                    result = start_session(fd, target, session, protocol, fallback, cursor);
                } catch (const std::bad_alloc &) {
                    result = "Insufficient memory for media.";
                }
                cursor.boundary();
                guard.lock();
                socket_fd = -1;
                if (fd >= 0) close(fd);
                if (!fallback || protocol == 3 || session != generation) break;
                --protocol;
            }
            const bool stopped = delivery.failed.exchange(false);
            if (auto failure = std::exchange(large_failure, {}); !failure.empty()) {
                // Clear the request first. The next socket is normal Split and
                // only an explicit click can try again.
                if (generation == session) {
                    want_large = false;
                    large_error = std::move(failure);
                    result = "Large buffers failed. " + large_error + " Retrying normal Split.";
                }
            } else if (stopped && want_split) {
                split_error = using_split ? "Split stopped. Delivery stalled or failed." :
                                            "Split setup failed.";
                want_split = want_qos = want_large = false;
                qos_state = QoSState::Idle;
                large_error.clear();
                if (generation == session) result = split_error + " Retrying Inline.";
                refresh = true;
            }
            using_split = false;
            const bool completed = phase == Phase::Finished;
            disconnected_locked();
            guard.unlock();
            obs_source_output_video(source, nullptr);
            guard.lock();
            if (generation == session) {
                if (!completed) last_error = result;
                report_locked(result);
                changed.wait_for(guard, 1s, [&] { return generation != session; });
            }
        }
    }

public:
    explicit Receiver(obs_source_t *s) : source(s), worker(&Receiver::run, this) {}

    ~Receiver()
    {
        {
            std::lock_guard guard(lock);
            exiting = true;
            reset_locked();
        }
        worker.join();
    }

    void update(obs_data_t *settings)
    {
        std::string local = obs_data_get_string(settings, "local");
        std::string sender = obs_data_get_string(settings, "sender");
        auto port = port_text(settings);
        Endpoint next{address(local.c_str()), address(sender.c_str()), fr::parse_port(port)};
        std::lock_guard guard(lock);
        // A deferred dialog may already have written drafts into the source
        // settings when OBS rebuilds it. Only update() commits the endpoint.
        applied_local = std::move(local);
        applied_sender = std::move(sender);
        applied_port = std::move(port);
        if (ep != next) {
            ep = next;
            connected_once = false;
            reconnects = 0;
            last_error.clear();
            reset_locked();
            remote.forget_results();
            speed_result = "No speed test yet.";
        }
    }

    void visibility(bool visible)
    {
        std::lock_guard guard(lock);
        shown = visible;
        if (visible) output = current_output();
        reset_locked();
    }

    // Opening Properties adds a preview (show) reference even for a hidden
    // source. Only a main-view activation may start the sender's capture.
    void activation(bool enabled)
    {
        std::lock_guard guard(lock);
        active = enabled;
        reset_locked();
    }

    // Before any other property. The Windows section now precedes the
    // addresses, and both share this guard.
    void guard_edits(obs_properties_t *props)
    {
        EditGuard *edit;
        {
            std::lock_guard guard(lock);
            edit = new EditGuard{edits, applied_local, applied_sender, applied_port};
        }
        obs_properties_set_param(props, edit, [](void *ptr) { delete static_cast<EditGuard *>(ptr); });
    }

    void tick()
    {
        {
            std::lock_guard guard(lock);
            if (shown) {
                if (auto settings = current_output(); settings != output) {
                    output = settings;
                    refresh = true;
                }
            }
            // AC-012. Tick also publishes zero rates on a stalled socket.
            if (phase == Phase::Receiving && window != Clock::time_point{}) {
                auto now = Clock::now();
                if (now-window >= 1s) {
                    media.publish(std::chrono::duration_cast<std::chrono::nanoseconds>(now-window).count());
                    window = now; // AC-096. Publish for the dock without rebuilding OBS widgets.
                }
            }
            // A blocked output must return before the worker can reuse its
            // buffers or reconnect. Interrupt the socket, never the OBS callback.
            if (using_split && delivery.overdue(fr::rx::Delivery::timeout)
                && !delivery.failed.exchange(true)) {
                if (socket_fd >= 0) shutdown(socket_fd, SHUT_RDWR);
                refresh = true;
            }
            // AC-177. An unanswered restart never costs the connection.
            if (remote.expire_restart(Clock::now())) {
                if (socket_fd >= 0) set_read_timeout(socket_fd, read_timeout);
                refresh = true;
            }
            if (remote.pending.id && !remote.restarting() && Clock::now() - remote.sent > 5s) {
                reset_locked();
                last_error = "Windows settings reply timed out.";
            }
            // Capture expiry (active -> saving) independently of final file close.
            const bool busy = trace.busy(), recording = trace.active() != 0, failed = trace.failed();
            if (trace_busy != busy || trace_active != recording || trace_failed != failed) {
                trace_busy = busy;
                trace_active = recording;
                trace_failed = failed;
                refresh = true;
            }
            if (!refresh || (edits->pending.load() && !force_refresh)) return;
            force_refresh = false;
            refresh = false;
        }
        obs_source_update_properties(source);
    }

    bool switch_mode(bool expected_split)
    {
        std::lock_guard guard(lock);
        if (want_split != expected_split || trace.busy() || edits->pending.load() ||
            phase != Phase::Receiving || remote.pending.id || delivery.failed) return false;
        // Selecting Split requests all three options, as on a new source.
        want_split = !want_split;
        want_qos = want_large = want_split;
        qos_state = QoSState::Idle;
        large_error.clear();
        split_error.clear();
        reset_locked();
        return true;
    }

    bool switch_qos(bool expected)
    {
        std::lock_guard guard(lock);
        if (!want_split || !using_split || expected != want_qos || trace.busy() ||
            edits->pending.load() || phase != Phase::Receiving || remote.pending.id || delivery.failed)
            return false;
        want_qos = !want_qos;
        qos_state = QoSState::Idle;
        reset_locked();
        return true;
    }

    bool switch_large(bool expected)
    {
        std::lock_guard guard(lock);
        if (!want_split || !using_split || expected != want_large || trace.busy() ||
            edits->pending.load() || phase != Phase::Receiving || remote.pending.id || delivery.failed)
            return false;
        want_large = !want_large;
        large_error.clear();
        reset_locked();
        return true;
    }

    // Local actions only. Never persist a trace request in the scene.
    bool trace_clicked(bool start, const uint64_t *expected_session = nullptr,
                       const uint64_t *expected_token = nullptr)
    {
        std::lock_guard guard(lock);
        if (expected_session && *expected_session != remote.session) return false;
        if (expected_token && *expected_token != trace.active()) return false;
        if (start) {
            if (trace.busy() || phase != Phase::Receiving || remote.pending.id || edits->pending.load())
                return false;
            traced = true;
            trace.start();
        } else {
            if (!trace.active()) return false;
            trace.stop();
        }
        refresh = true;
        return true;
    }

    enum class SpeedAction { Arm, Confirm, Cancel };

    bool speed_clicked(obs_properties_t *props, SpeedAction action)
    {
        auto *state = static_cast<EditGuard *>(obs_properties_get_param(props));
        if (!state || state->edits != edits) return false;
        auto &edit = *state;
        std::lock_guard guard(lock);
        if (edit.session != remote.session) return false;
        if (action == SpeedAction::Cancel) {
            if (!testing_locked()) return false;
            reset_locked();
            speed_result = "Incomplete. Test cancelled.";
            return true;
        }
        if (edits->pending.load() || !speed_available_locked() || socket_fd < 0) return false;
        auto *confirm = obs_properties_get(props, "speed_confirm");
        if (!confirm) return false;
        const auto now = Clock::now();
        if (action == SpeedAction::Arm) {
            edit.armed_epoch = edits->epoch.load();
            edit.deadline = now + 10s;
            obs_property_set_description(confirm, "Confirm within 10 seconds to pause media and start test");
            obs_property_set_enabled(confirm, true);
            return true;
        }
        const auto expires = std::exchange(edit.deadline, Clock::time_point{});
        obs_property_set_enabled(confirm, false);
        if (expires == Clock::time_point{} || edit.armed_epoch != edits->epoch.load()) return false;
        if (now >= expires) {
            obs_property_set_description(confirm, "Confirmation expired. Prepare again.");
            return true; // Refresh this form only. No request went to the sender.
        }
        // One byte on the existing stream. Never block the OBS UI on I/O.
        if (send(socket_fd, "B", 1, MSG_DONTWAIT) != 1) {
            reset_locked();
            last_error = "Could not request speed test.";
            speed_result = "Incomplete. Could not request speed test.";
            return false;
        }
        clear_media_locked();
        phase = Phase::Requested;
        requested = Clock::now();
        speed_result = "Waiting for sender to pause media.";
        refresh = true;
        return true;
    }

    // OBS spin boxes emit changes only on commit. Hold updates before the
    // first keystroke to keep state transitions from losing input.
    bool toggle_editor(obs_properties_t *props)
    {
        auto &edit = *static_cast<EditGuard *>(obs_properties_get_param(props));
        std::lock_guard guard(lock);
        if (!edit.enabled || edit.endpoint_edit || !speed_available_locked() ||
            edit.session != remote.session || edit.protocol != remote.protocol ||
            edit.saved.revision != remote.current.revision) return false;
        edit.editing = !edit.editing;
        if (!edit.editing) {
            edit.enabled = false;
            refresh = true; // rebuild from the sender, discarding local fields
        }
        edit.buttons(props);
        return true;
    }

    bool remote_clicked(obs_properties_t *props, bool apply)
    {
        auto &edit = *static_cast<EditGuard *>(obs_properties_get_param(props));
        std::lock_guard guard(lock);
        const auto &saved = remote.current;
        if (edit.editing != apply || edit.endpoint_edit || !edit.enabled || !speed_available_locked() || socket_fd < 0 ||
            !saved.revision || edit.session != remote.session || edit.protocol != remote.protocol ||
            edit.saved.revision != saved.revision || edit.saved.cursors != saved.cursors ||
            edit.saved.width != saved.width || edit.saved.height != saved.height ||
            !shown || !active || (!apply && edit.dirty)) return false;
        fr::Request q{'R', remote.serial + 1, 0, 0, 0, 0};
        if (apply) {
            if (!fr::choose(saved.width, saved.height, edit.fps, edit.mbps)) return false;
            // Protocol 6: 1 = display only (off), 2 = app capture on fullscreen (on).
            const uint32_t capture = remote.protocol >= 6 ? (edit.capture ? 2u : 1u) : 0u;
            q = {'A', q.id, saved.revision, edit.mbps, edit.fps, capture,
                 remote.protocol >= 7 ? edit.cursors : 0u};
        }
        if (!q.id || !fr::valid_request(q, remote.protocol)) return false;
        remote.serial = q.id;
        remote.sent = Clock::now();
        remote.pending = q;
        edit.enabled = false;
        edit.hold(false);
        force_refresh = refresh = true;
        // Never send the v7 cursor flags to a legacy endpoint.
        const auto bytes = fr::request_size(remote.protocol);
        if (send(socket_fd, &q, bytes, MSG_DONTWAIT) != static_cast<ssize_t>(bytes)) {
            reset_locked();
            last_error = "Could not send Windows settings request.";
            return false;
        }
        return true;
    }

    // AC-175–177. One explicit, unsaved request on the existing connection.
    bool reconnect_clicked(obs_properties_t *props, bool audio)
    {
        auto *state = static_cast<EditGuard *>(obs_properties_get_param(props));
        if (!state || state->edits != edits) return false;
        auto &edit = *state;
        std::lock_guard guard(lock);
        if (!edit.reconnect_available || edit.dirty || edit.session != remote.session ||
            edit.protocol != remote.protocol || edit.saved.revision != remote.current.revision ||
            edit.saved.width != remote.current.width || edit.saved.height != remote.current.height ||
            !reconnect_available_locked()) return false;
        // One request at a time. The next click needs a result or the time limit.
        const auto now = Clock::now();
        const auto q = remote.restart_request(audio);
        if (!q.op) return false;
        const auto bytes = fr::request_size(remote.protocol);
        const auto sent = send(socket_fd, &q, bytes, MSG_DONTWAIT);
        if (sent <= 0) {
            // Nothing left this Mac. The reader handles a real disconnect.
            remote.restart_result = std::string(audio ? "Audio" : "Video") +
                                    " reconnect could not be sent. You can try again.";
        } else if (sent != static_cast<ssize_t>(bytes)) {
            // A partial record cannot be completed without blocking OBS.
            remote.restart_sent(q, now);
            reset_locked();
            last_error = "Could not send the complete reconnect request.";
        } else {
            remote.restart_sent(q, now);
            set_read_timeout(socket_fd, restart_read_timeout);
        }
        // Lock this dialog until tick rebuilds it from the new state.
        edit.reconnect_available = edit.enabled = edit.trace_available = edit.switch_available = false;
        edit.reconnect_text = remote.restart_result;
        edit.protect_controls(props);
        refresh = true;
        return true;
    }

    struct Display {
        std::string message = "Configure endpoints";
        std::string speed;
        bool receiving = false;
        bool testing = false;
        bool can_start = false;
        bool warning = false;
        fr::Report saved{};
        uint64_t session = 0;
        int protocol = 5;
        bool selection_only = false;
        std::string capture_mode = "Capture mode · Unavailable";
        std::string cursor_status = "System cursor · Unavailable";
        std::string devices = "Reading Windows devices…";
        std::string result{};
        std::string sender = "Windows Sender not connected";
        std::string rates = "Media statistics unavailable";
        std::string diagnostics = "Reconnects 0 · Last error: none";
        bool recording = false, can_trace = false;
        std::string trace_status = "Off";
        // Without an instance, describe what a new source requests.
        bool split = true, can_switch = false, raise = true;
        bool large = true;
        std::string buffers = "Large buffers · Requested";
        std::string priority = "Receiver priority · Raise requested";
        std::string mode = "Receiver · Requested Split · Active —";
        bool can_reconnect = false;
        std::string reconnect = "Reconnect is available after Windows connects.";
        std::string audio_input = "Received audio · Unavailable";
    };

    uint64_t monitor_id() const { return instance; }

    Display display()
    {
        std::lock_guard guard(lock);
        return display_locked();
    }

    fr::monitor::Snapshot monitor_snapshot()
    {
        std::lock_guard guard(lock);
        const auto d = display_locked();
        fr::monitor::Snapshot out;
        out.id = instance;
        out.session = d.session;
        out.token = trace.active();
        out.recording = out.token != 0;
        out.can_start = d.can_trace;
        out.trace = d.trace_status;
        out.status = d.message;
        auto strip = [](const std::string &text, std::string_view prefix) {
            return text.starts_with(prefix) ? text.substr(prefix.size()) : text;
        };
        out.capture = strip(d.capture_mode, "Capture mode · ");
        out.sender = strip(d.sender, "Windows Sender ");
        out.receiver = FR_VERSION " · Build " FR_BUILD;
        out.mode = d.receiving ? (using_split ? "Split" : "Inline") : "—";
        out.priority = want_qos ? fr::rx::qos_status(qos_state) : "Normal";
        out.buffers = strip(d.buffers, "Large buffers · ");
        out.reconnects = std::to_string(reconnects);
        out.error = last_error.empty() ? "None" : last_error;
        if (d.receiving && target_fps) out.target = std::to_string(target_fps);
        if (d.receiving && media.ready) {
            char value[64];
            std::snprintf(value, sizeof value, "%.1f", media.fps);
            out.received = value;
            std::snprintf(value, sizeof value, "%.2f", media.mbps);
            out.mbps = value;
            out.skipped = std::to_string(media.skipped);
        }
        out.split = using_split;
        out.queues = using_split && d.receiving && !delivery.failed;
        if (out.queues) {
            const auto pair = delivery.waiting.load(std::memory_order_relaxed);
            const auto depth = large_active ? fr::rx::large_depth : fr::rx::normal_depth;
            out.video = unsigned(pair >> 32);
            out.audio_ms = 1000.0 * uint32_t(pair) / fr::sample_rate;
            out.video_limit = unsigned(depth.waiting_videos);
            out.audio_limit_ms = 1000.0 * depth.audio_frames / fr::sample_rate;
        }
        return out;
    }

private:
    Display display_locked()
    {
        Display out{status, speed_result, phase == Phase::Receiving, testing_locked(), speed_available_locked()};
        const bool busy = trace.busy();
        out.recording = trace.active() != 0;
        out.can_trace = !busy && out.receiving && !remote.pending.id && !edits->pending.load();
        out.split = want_split;
        out.raise = want_qos;
        out.priority = "Receiver priority · Normal";
        if (want_qos)
            out.priority = std::string("Receiver priority · Raise requested · ") +
                           fr::rx::qos_status(qos_state);
        out.large = want_large;
        out.buffers = "Large buffers · Normal";
        if (want_large) {
            // The queue can be active while macOS grants a smaller socket buffer.
            out.buffers = std::string("Large buffers · Requested · ") + (large_active ?
                "Queue active, up to " + std::to_string(fr::rx::large_depth.waiting_videos) +
                " waiting video frames and " +
                std::to_string(fr::rx::large_depth.audio_frames * 1000 / fr::sample_rate) + " ms audio" :
                std::string("Queue pending"));
            const auto wanted = std::to_string(large_receive_buffer);
            if (!large_actual)
                out.buffers += " · Receive buffer pending, " + wanted + " bytes requested";
            else
                out.buffers += " · Actual receive buffer " + std::to_string(large_actual) + " bytes" +
                    (large_actual < large_receive_buffer ? ", reduced from " + wanted + " requested" : "");
        } else if (!large_error.empty()) {
            out.buffers = "Large buffers · Failed, reverted to normal · " + large_error;
        }
        out.can_switch = out.can_trace && !delivery.failed;
        out.mode = std::string("Receiver · Requested ") + (want_split ? "Split" : "Inline") +
                   " · Active " + (out.receiving ? (using_split ? "Split" : "Inline") : "—");
        if (using_split && delivery.failed)
            out.mode += " · Stopping, waiting for delivery to return";
        if (!split_error.empty()) out.mode += " · " + split_error;
        if (using_split || delivery.completed || delivery.discarded) {
            out.mode += " · Split lifetime: delivered " + std::to_string(delivery.completed.load()) +
                ", discarded " + std::to_string(delivery.discarded.load()) +
                ", waits " + std::to_string(delivery.waits.load()) +
                ", total/max µs " + std::to_string(delivery.wait_ns.load()/1000) + "/" +
                std::to_string(delivery.max_wait_ns.load()/1000);
        }
        if (traced) {
            out.trace_status = trace.failed() ? "Failed to save" : out.recording ? "Recording" :
                               busy ? "Saving" : "Saved";
            out.trace_status += " · Rows " + std::to_string(trace.written()) +
                                " · Lost " + std::to_string(trace.lost());
        }
        if (!sender_label.empty()) out.sender = sender_label;
        out.selection_only = remote.selection_only;
        out.saved = remote.current;
        out.session = remote.session;
        out.protocol = remote.protocol;
        // Reflects the sender's reported state, never the saved option.
        if (remote.protocol >= 6 && remote.current.revision && !out.testing) {
            switch (remote.current.active) {
            case fr::DesktopFrames: out.capture_mode = "Capture mode · Display (DXGI)"; break;
            case fr::AppFrames: out.capture_mode = "Capture mode · Application (WGC)"; break;
            case fr::Retrying: out.capture_mode = "Capture mode · Retrying"; break;
            default: out.capture_mode = "Capture mode · Waiting"; break;
            }
        }
        // AC-130/133. A saved preference does not guarantee that Windows can
        // apply it. Only associate an applied state with an active capture.
        if (!sender_label.empty() && remote.protocol < 7) {
            out.cursor_status = "System cursor controls unavailable. Update the Windows sender to protocol 7.";
        } else if (remote.protocol >= 7 && remote.current.revision && !out.testing) {
            const auto &r = remote.current;
            const bool desktop = r.active == fr::DesktopFrames;
            const bool app = r.active == fr::AppFrames;
            out.cursor_status = desktop ? "System cursor (DXGI) · " : app ? "System cursor (WGC) · " :
                                "System cursor · ";
            if (r.cursor_status == fr::CursorUnsupported) out.cursor_status += "Unsupported";
            else if (r.cursor_status == fr::CursorFailed) out.cursor_status += "Could not apply setting";
            else if (r.cursor_status == fr::CursorApplied && (desktop || app))
                out.cursor_status += (r.cursors & (desktop ? 1u : 2u)) ? "On (applied)" : "Off (applied)";
            else out.cursor_status += "Waiting for confirmation";
        }
        out.can_reconnect = reconnect_available_locked();
        out.reconnect = reconnect_text_locked();
        if (!remote.devices.empty()) out.devices = remote.devices;
        out.result = remote.pending.op == 'A' ? "Waiting for Windows to confirm the save…" :
                     // A restart reports in its own label, never as a settings result.
                     remote.pending.op == 'R' ? "Refreshing Windows settings…" : remote.result;
        out.diagnostics = "Reconnects " + std::to_string(reconnects) +
            " · Last error: " + (last_error.empty() ? "none" : last_error);
        if (retired_readers)
            out.diagnostics += " · Readers retired after QoS restore failure: " + std::to_string(retired_readers);
        if (out.receiving) {
            out.rates = "Measuring media…";
            if (media.ready) {
                char line[192];
                std::snprintf(line, sizeof line,
                    "Target %u fps · Received %.1f fps · Media %.2f Mbps · Skipped video ticks %llu",
                    target_fps, media.fps, media.mbps, static_cast<unsigned long long>(media.skipped));
                out.rates = line;
            }
        }
        if (edits->pending.load()) out.can_start = false;
        if (!fr::valid_port(ep.port)) out.message = "Invalid TCP port. Connection stopped.";
        else if (!ep.valid()) out.message = "Enter the two private IPv4 addresses on the dedicated network.";
        else if (!shown || !active) out.message = "Inactive. Connection stopped.";
        else if (status.empty()) out.message = "Connecting";
        else if (out.receiving) {
            const auto channels = fr::channel_count(input_profile);
            // AC-175. The media header, never the Windows mix or OBS output.
            out.audio_input = std::string("Received audio · ") + audio_description(channels);
            std::string reason;
            if (!channels && remote.protocol >= 8 && remote.current.revision)
                reason = audio_reason(remote.sound);
            if (!reason.empty()) out.audio_input += ". " + reason;
            auto color = fr::is_hdr(input_profile) ? VIDEO_CS_2100_PQ : VIDEO_CS_709;
            std::string differences;
            if (output.color != color) differences += " color space,";
            if (!output.high_depth) differences += " bit depth,";
            if (channels && output.layout != speakers(channels)) differences += " channel layout,";
            if (channels && output.rate != fr::sample_rate) differences += " sample rate,";
            if (!differences.empty()) {
                differences.back() = '.';
                out.message += ". OBS output differs in" + differences;
            }
            if (!reason.empty()) out.message += (differences.empty() ? ". " : " ") + reason;
            out.warning = !channels || !differences.empty();
        }
        if (fr::valid_port(ep.port)) out.message += " · Configured TCP port " + std::to_string(ep.port);
        return out;
    }
};

obs_properties_t *properties(void *context)
{
    auto *props = obs_properties_create();
    // Avoid connecting to a partially typed IPv4 address or port.
    obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);
    auto state = context ? static_cast<Receiver *>(context)->display() : Receiver::Display{};
    auto wrapped = [props](const char *key, const std::string &text) {
        auto *label = obs_properties_add_text(props, key, text.c_str(), OBS_TEXT_INFO);
        obs_property_text_set_info_word_wrap(label, true);
        return label;
    };
    // AC-175. Reception, reconnect, Windows settings, addresses and receiver
    // options, then statistics, diagnostics and the speed test.
    auto *info = wrapped("status", state.message);
    if (state.warning || (!state.receiving && !state.testing))
        obs_property_text_set_info_type(info, OBS_TEXT_INFO_WARNING);
    auto reconnect = [](obs_properties_t *p, obs_property_t *button, void *data) {
        return data && static_cast<Receiver *>(data)->reconnect_clicked(
            p, std::string_view(obs_property_name(button)) == "reconnect_audio");
    };
    for (auto [key, text] : {std::pair{"reconnect_audio", "Reconnect audio"},
                             std::pair{"reconnect_video", "Reconnect video"}})
        obs_property_set_enabled(obs_properties_add_button2(props, key, text, reconnect, context),
                                 state.can_reconnect);
    wrapped("reconnect_status", state.reconnect);
    if (context) {
        static_cast<Receiver *>(context)->guard_edits(props);
        auto &edit = *static_cast<EditGuard *>(obs_properties_get_param(props));
        edit.reconnect_available = state.can_reconnect;
        edit.reconnect_text = state.reconnect;
        edit.protocol = state.protocol;
        edit.enabled = state.can_start;
        edit.trace_available = state.can_trace;
        edit.session = state.session;
        edit.switch_available = state.can_switch;
        edit.requested_split = state.split;
        edit.requested_qos = state.raise;
        edit.requested_large = state.large;
    }
    if (state.saved.revision) {
        auto &edit = *static_cast<EditGuard *>(obs_properties_get_param(props));
        edit.saved = state.saved;
        edit.protocol = state.protocol;
        auto rates = (state.selection_only ? "Format selection only · " : "Windows media limit · ") + std::to_string(edit.saved.mbps) +
                     " Mbps · " + std::to_string(edit.saved.fps) + " fps";
        if (state.protocol >= 6)
            rates += edit.saved.capture == 2 ? " · App capture for fullscreen On" : " · App capture for fullscreen Off";
        auto read = [](obs_properties_t *p, obs_property_t *, void *data) {
            return static_cast<Receiver *>(data)->remote_clicked(p, false);
        };
        auto apply = [](obs_properties_t *p, obs_property_t *, void *data) {
            return static_cast<Receiver *>(data)->remote_clicked(p, true);
        };
        auto toggle = [](obs_properties_t *p, obs_property_t *, void *data) {
            return static_cast<Receiver *>(data)->toggle_editor(p);
        };
        obs_properties_add_button2(props, "remote_edit", "Edit Windows settings", toggle, context);
        auto *limit = obs_properties_add_int(props, "remote_mbps",
            state.selection_only ? "Format selection (Mbps)" : "Media limit (Mbps)", 1, 100000, 1);
        auto *fps = obs_properties_add_int(props, "remote_fps", "Target FPS", 1, 240, 1);
        for (auto *field : {limit, fps}) {
            obs_property_set_enabled(field, edit.enabled);
            obs_property_set_modified_callback2(field, EditGuard::changed, &edit);
        }
        if (state.protocol >= 6) {
            auto *capture = obs_properties_add_bool(props, "remote_capture",
                "Use app capture for fullscreen and borderless windows");
            obs_property_set_enabled(capture, edit.enabled);
            obs_property_set_modified_callback2(capture, EditGuard::changed, &edit);
            auto *note = obs_properties_add_text(props, "remote_capture_warning",
                "When off, the entire desktop is sent, including overlays and notifications. Switching to an ordinary window also shares the desktop.",
                OBS_TEXT_INFO);
            obs_property_text_set_info_word_wrap(note, true);
            obs_property_text_set_info_type(note, OBS_TEXT_INFO_WARNING);
        }
        if (state.protocol >= 7) {
            for (auto [key, text] : {std::pair{"remote_cursor_dxgi", "Include system cursor in display capture (DXGI)"},
                                     std::pair{"remote_cursor_wgc", "Include system cursor in app capture (WGC)"}}) {
                auto *field = obs_properties_add_bool(props, key, text);
                obs_property_set_enabled(field, edit.enabled);
                obs_property_set_modified_callback2(field, EditGuard::changed, &edit);
            }
            auto *note = obs_properties_add_text(props, "remote_cursor_warning",
                "The cursor becomes part of the video, including recordings and live streams. "
                "Turning it off cannot remove cursors already in the image or drawn by a game.",
                OBS_TEXT_INFO);
            obs_property_text_set_info_word_wrap(note, true);
            obs_property_text_set_info_type(note, OBS_TEXT_INFO_WARNING);
        }
        obs_properties_add_text(props, "remote_preview", "Expected format", OBS_TEXT_INFO);
        auto *gap = obs_properties_add_text(props, "remote_warning",
            state.selection_only ?
            "Actual traffic can exceed this value. Changing format, FPS or capture mode can interrupt recording. "
            "Cancel in OBS cannot undo a Windows save." :
            "This sender enforces a media limit. Changing rates may interrupt recording. "
            "Cancel in OBS cannot undo a Windows save.",
            OBS_TEXT_INFO);
        obs_property_text_set_info_word_wrap(gap, true);
        obs_property_text_set_info_type(gap, OBS_TEXT_INFO_WARNING);
        obs_properties_add_button2(props, "remote_apply", "Save and apply to Windows", apply, context);
        if (!state.result.empty())
            obs_properties_add_text(props, "remote_result", state.result.c_str(), OBS_TEXT_INFO);
        obs_properties_add_button2(props, "remote_refresh", "Refresh Windows devices and settings", read, context);
        // The received layout and the current Windows mix can differ.
        wrapped("audio_input", state.audio_input);
        wrapped("remote_devices", state.devices);
        obs_properties_add_text(props, "remote_rates", rates.c_str(), OBS_TEXT_INFO);
        if (state.protocol >= 7) {
            std::string saved = "System cursor saved on Windows · DXGI ";
            saved += (edit.saved.cursors & 1u) ? "On" : "Off";
            saved += (edit.saved.cursors & 2u) ? " · WGC On" : " · WGC Off";
            wrapped("cursor_saved", saved);
        }
    } else if (!state.result.empty()) {
        obs_properties_add_text(props, "remote_result", state.result.c_str(), OBS_TEXT_INFO);
    }
    wrapped("sender_version", state.sender);
    wrapped("capture_mode", state.capture_mode);
    wrapped("cursor_status", state.cursor_status);

    auto *local = obs_properties_add_text(props, "local", "Local IPv4 (Mac)", OBS_TEXT_DEFAULT);
    auto *sender = obs_properties_add_text(props, "sender", "Sender IPv4 (Windows)", OBS_TEXT_DEFAULT);
    // AC-124. Keep the exact text until commit. A spin box would silently
    // clamp invalid input and allow values between 49151 and the legacy port.
    auto *port = obs_properties_add_text(props, "port", "Sender TCP port", OBS_TEXT_DEFAULT);
    if (context)
        for (auto *field : {local, sender, port})
            obs_property_set_modified_callback2(field, EditGuard::changed, obs_properties_get_param(props));
    auto *notice = wrapped("port_notice",
        "Enter 1024–49151 (default 42110). Use 52110 only for older builds. Windows may reserve it. "
        "Set the same port on Windows separately. OK saves this source even offline. "
        "Changing ports interrupts video and audio until reconnection. Invalid input stops the connection.");
    obs_property_text_set_info_type(notice, OBS_TEXT_INFO_WARNING);

    wrapped("rx_mode", state.mode);
    auto *mode_warning = wrapped("rx_warning",
        "Changing receiver mode, priority or buffers reconnects immediately and leaves a gap in "
        "video and audio, including in recordings. Sources start with Split, raised priority and "
        "large buffers requested each time they are created or OBS starts. Your changes are not "
        "saved. An option that fails is not retried until you change it. Large buffers can add "
        "delay and memory use. Split is experimental.");
    obs_property_text_set_info_type(mode_warning, OBS_TEXT_INFO_WARNING);
    auto *change = obs_properties_add_button2(props, "rx_switch",
        state.split ? "Switch to Inline and reconnect" :
                      "Switch to Split with raised priority and large buffers, and reconnect",
        [](obs_properties_t *p, obs_property_t *, void *data) {
            auto *edit = static_cast<EditGuard *>(obs_properties_get_param(p));
            return data && edit && edit->switch_available &&
                static_cast<Receiver *>(data)->switch_mode(edit->requested_split);
        }, context);
    obs_property_set_enabled(change, state.can_switch);
    if (state.split) {
        wrapped("rx_qos", state.priority);
        auto *option = obs_properties_add_button2(props, "rx_qos_switch",
            state.raise ? "Restore normal receiver priority and reconnect" :
                          "Raise receiver priority and reconnect",
            [](obs_properties_t *p, obs_property_t *, void *data) {
                auto *edit = static_cast<EditGuard *>(obs_properties_get_param(p));
                return data && edit && edit->switch_available && edit->requested_split &&
                       static_cast<Receiver *>(data)->switch_qos(edit->requested_qos);
            }, context);
        obs_property_set_enabled(option, state.can_switch);
        wrapped("rx_large", state.buffers);
        option = obs_properties_add_button2(props, "rx_large_switch",
            state.large ? "Restore normal buffers and reconnect" :
                          "Use large buffers and reconnect",
            [](obs_properties_t *p, obs_property_t *, void *data) {
                auto *edit = static_cast<EditGuard *>(obs_properties_get_param(p));
                return data && edit && edit->switch_available && edit->requested_split &&
                       static_cast<Receiver *>(data)->switch_large(edit->requested_large);
            }, context);
        obs_property_set_enabled(option, state.can_switch);
    }

    // Only refresh labels. Do not recreate EditGuard, reapply settings or
    // issue a Windows request, even while the user is editing a draft.
    auto *stats = obs_properties_add_button2(props, "stats_refresh", "Refresh statistics",
        [](obs_properties_t *p, obs_property_t *, void *data) {
            if (!data) return false;
            auto latest = static_cast<Receiver *>(data)->display();
            auto update = [p](const char *key, const std::string &text) {
                if (auto *label = obs_properties_get(p, key))
                    obs_property_set_description(label, text.c_str());
            };
            update("media_stats", latest.rates);
            update("audio_input", latest.audio_input);
            update("capture_mode", latest.capture_mode);
            update("cursor_status", latest.cursor_status);
            update("diagnostics", latest.diagnostics);
            update("rx_mode", latest.mode);
            update("speed_result", latest.speed);
            update("rx_status", latest.trace_status + " · Local TSV in ~/Library/Logs/FrameRelay");
            return true;
        }, context);
    obs_property_set_enabled(stats, context != nullptr);
    wrapped("media_stats", state.rates);
    wrapped("diagnostics", state.diagnostics);
    auto trace_button = [](obs_properties_t *, obs_property_t *button, void *data) {
        return data && static_cast<Receiver *>(data)->trace_clicked(
            std::string_view(obs_property_name(button)) == "rx_start");
    };
    auto *trace = obs_properties_add_button2(props, state.recording ? "rx_stop" : "rx_start",
        state.recording ? "Stop receiver diagnostics" : "Start receiver diagnostics (5 min)",
        trace_button, context);
    obs_property_set_enabled(trace, state.recording || state.can_trace);
    wrapped("rx_status", state.trace_status + " · Local TSV in ~/Library/Logs/FrameRelay");
    auto *warning = obs_properties_add_text(props, "speed_warning",
        "The 180-second speed test interrupts video and audio, including in recordings. "
        "The test uses all available bandwidth.", OBS_TEXT_INFO);
    obs_property_text_set_info_type(warning, OBS_TEXT_INFO_WARNING);
    obs_property_text_set_info_word_wrap(warning, true);
    auto arm = [](obs_properties_t *p, obs_property_t *, void *data) {
        return data && static_cast<Receiver *>(data)->speed_clicked(p, Receiver::SpeedAction::Arm);
    };
    auto cancel = [](obs_properties_t *p, obs_property_t *, void *data) {
        return data && static_cast<Receiver *>(data)->speed_clicked(p, Receiver::SpeedAction::Cancel);
    };
    auto *button = obs_properties_add_button2(props, "speed",
        state.testing ? "Cancel speed test" : "Prepare 180-second speed test",
        state.testing ? +cancel : +arm, context);
    obs_property_set_enabled(button, state.can_start || state.testing);
    if (!state.testing) {
        auto *confirm = obs_properties_add_button2(props, "speed_confirm",
            "Confirm within 10 seconds to pause media and start test",
            [](obs_properties_t *p, obs_property_t *, void *data) {
                return data && static_cast<Receiver *>(data)->speed_clicked(p, Receiver::SpeedAction::Confirm);
            }, context);
        obs_property_set_enabled(confirm, false);
    }
    auto *result = obs_properties_add_text(props, "speed_result", state.speed.c_str(), OBS_TEXT_INFO);
    obs_property_text_set_info_word_wrap(result, true);
    // AC-011. Independent of connection status and the sender build.
    obs_properties_add_text(props, "receiver_version",
                            "macOS OBS Plugin " FR_VERSION " · Build " FR_BUILD, OBS_TEXT_INFO);
    return props;
}
// The frontend callback runs on the UI thread and never calls back into OBS
// with an operation that could dispatch another event.
fr::upgrade::OutputLock output_lock;
fr::upgrade::OutputActivity output_activity;
bool output_callback_registered = false;

CFRunLoopTimerRef output_timer{};

void sample_outputs()
{
    const bool active = obs_frontend_recording_active() || obs_frontend_recording_paused() ||
        obs_frontend_streaming_active() || obs_frontend_replay_buffer_active() ||
        obs_frontend_virtualcam_active();
    output_lock.publish(output_activity.idle(active));
}

// OBS can suppress frontend events while deferring saves. Require an
// independent main-thread sample when the Homebrew guard is waiting.
void check_output_request(CFRunLoopTimerRef, void *)
{
    if (output_lock.requested())
        sample_outputs();
}

void output_event(enum obs_frontend_event event, void *)
{
    using Output = fr::upgrade::OutputActivity::Output;
    switch (event) {
    case OBS_FRONTEND_EVENT_FINISHED_LOADING:
        output_activity.loaded();
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STARTING:
    case OBS_FRONTEND_EVENT_RECORDING_STARTED:
    case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
    case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
    case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
        output_activity.busy(Output::recording);
        output_lock.publish(false);
        return;
    case OBS_FRONTEND_EVENT_STREAMING_STARTING:
    case OBS_FRONTEND_EVENT_STREAMING_STARTED:
    case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
        output_activity.busy(Output::streaming);
        output_lock.publish(false);
        return;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING:
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED:
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPING:
        output_activity.busy(Output::replay);
        output_lock.publish(false);
        return;
    case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED:
        output_activity.busy(Output::camera);
        output_lock.publish(false);
        return;
    case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
        output_activity.stopped(Output::recording);
        break;
    case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
        output_activity.stopped(Output::streaming);
        break;
    case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED:
        output_activity.stopped(Output::replay);
        break;
    case OBS_FRONTEND_EVENT_VIRTUALCAM_STOPPED:
        output_activity.stopped(Output::camera);
        break;
    case OBS_FRONTEND_EVENT_EXIT:
        fr::monitor::shutdown();
        // OBS destroys its frontend API after dispatching EXIT.
        output_callback_registered = false;
        [[fallthrough]];
    case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
        output_activity.exiting();
        output_lock.publish(false);
        return;
    default:
        return;
    }
    sample_outputs();
}
} // namespace

namespace fr::monitor {
namespace {
// OBS enumerates public inputs with a strong reference. Never keep a raw
// Receiver in the UI or use a source name/UUID as an instance identity.
Receiver *receiver(obs_source_t *source)
{
    if (obs_source_get_type_data(source) != &receiver_type || obs_source_removed(source)) return nullptr;
    return static_cast<Receiver *>(obs_obj_get_data(source));
}

auto acquire(uint64_t id)
{
    struct Search { uint64_t id; obs_source_t *found{}; } search{id};
    obs_enum_sources([](void *data, obs_source_t *source) {
        auto &s = *static_cast<Search *>(data);
        const auto *r = receiver(source);
        if (!r || r->monitor_id() != s.id) return true;
        s.found = obs_source_get_ref(source);
        return false;
    }, &search);
    return std::unique_ptr<obs_source_t, decltype(&obs_source_release)>(search.found, obs_source_release);
}
} // namespace

std::vector<Source> sources()
{
    std::vector<Source> list;
    obs_enum_sources([](void *data, obs_source_t *source) {
        if (const auto *r = receiver(source)) {
            const char *name = obs_source_get_name(source);
            try {
                static_cast<std::vector<Source> *>(data)->push_back({r->monitor_id(), name ? name : ""});
            } catch (...) { return false; }
        }
        return true;
    }, &list);
    std::sort(list.begin(), list.end(), [](auto &a, auto &b) { return a.id < b.id; });
    return list;
}

Snapshot read(uint64_t id)
{
    auto source = acquire(id);
    auto *r = source ? receiver(source.get()) : nullptr;
    return r && r->monitor_id() == id ? r->monitor_snapshot() : Snapshot{};
}

bool diagnostic(uint64_t id, uint64_t session, uint64_t token, bool start)
{
    auto source = acquire(id);
    auto *r = source ? receiver(source.get()) : nullptr;
    return r && r->monitor_id() == id && start == (token == 0) &&
           r->trace_clicked(start, &session, &token);
}
} // namespace fr::monitor

bool obs_module_load()
{
    obs_source_info info{};
    info.id = "framerelay";
    info.type_data = &receiver_type;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = [](void *) { return "FrameRelay"; };
    info.get_defaults = [](obs_data_t *settings) {
        // libobs assigns the default's type to the entire item. Never
        // reinterpret existing user data of a different type as a string.
        if (!obs_data_has_user_value(settings, "port"))
            obs_data_set_default_string(settings, "port", std::to_string(fr::port).c_str());
    };
    info.create = [](obs_data_t *settings, obs_source_t *source) -> void * {
        try {
            auto receiver = std::make_unique<Receiver>(source);
            receiver->update(settings);
            return receiver.release();
        } catch (...) {
            blog(LOG_ERROR, "[FrameRelay] Receiver startup failed.");
            return nullptr;
        }
    };
    info.destroy = [](void *ctx) { delete static_cast<Receiver *>(ctx); };
    info.update = [](void *ctx, obs_data_t *d) { static_cast<Receiver *>(ctx)->update(d); };
    info.get_properties = properties;
    info.show = [](void *ctx) { static_cast<Receiver *>(ctx)->visibility(true); };
    info.hide = [](void *ctx) { static_cast<Receiver *>(ctx)->visibility(false); };
    info.activate = [](void *ctx) { static_cast<Receiver *>(ctx)->activation(true); };
    info.deactivate = [](void *ctx) { static_cast<Receiver *>(ctx)->activation(false); };
    info.video_tick = [](void *ctx, float) { static_cast<Receiver *>(ctx)->tick(); };
    obs_register_source(&info);
    if (obs_frontend_get_main_window()) {
        fr::monitor::install();
        output_activity = {};
        output_lock.publish(false);
        obs_frontend_add_event_callback(output_event, nullptr);
        output_callback_registered = true;
        output_timer = CFRunLoopTimerCreate(nullptr, CFAbsoluteTimeGetCurrent() + 0.5, 0.5,
                                           0, 0, check_output_request, nullptr);
        if (output_timer)
            CFRunLoopAddTimer(CFRunLoopGetMain(), output_timer, kCFRunLoopCommonModes);
    }
    return true;
}

void obs_module_unload()
{
    fr::monitor::shutdown();
    if (output_timer) {
        CFRunLoopTimerInvalidate(output_timer);
        CFRelease(output_timer);
        output_timer = nullptr;
    }
    if (output_callback_registered) {
        output_lock.publish(false);
        obs_frontend_remove_event_callback(output_event, nullptr);
        output_callback_registered = false;
    }
    output_lock.close();
}
