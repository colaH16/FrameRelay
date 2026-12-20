// FrameRelay adapts xObsBeam's asynchronous media input model.
// Copyright (c) 2023-2024 YorVeX. See LICENSE-Beam.
#include "../common/wire.hpp"
#include "../common/packed.hpp"
#include <obs-module.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

OBS_DECLARE_MODULE()

namespace {
using namespace std::chrono_literals;

uint32_t address(const char *text)
{
    in_addr ip{};
    if (inet_pton(AF_INET, text, &ip) != 1) return 0;
    const auto host = ntohl(ip.s_addr);
    return fr::private_ip(host) ? host : 0;
}

struct Endpoint {
    uint32_t local{}, sender{};
    bool operator==(const Endpoint &) const = default;
    bool valid() const
    {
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

bool dial(int fd, Endpoint ep, unsigned index)
{
    int one = 1;
    // The sender may need three seconds to diagnose a missing first HDR frame.
    timeval timeout{5, 0};
    if (setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &index, sizeof index) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout))
        return false;

    sockaddr_in addr{};
    addr.sin_len = sizeof addr;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(ep.local);
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr)) return false;
    addr.sin_addr.s_addr = htonl(ep.sender);
    addr.sin_port = htons(fr::port);
    if (fcntl(fd, F_SETFL, O_NONBLOCK)) return false;
    if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr)) {
        if (errno != EINPROGRESS) return false;
        pollfd pfd{fd, POLLOUT, 0};
        int error = 0;
        socklen_t len = sizeof error;
        if (poll(&pfd, 1, 1000) != 1 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error)
            return false;
    }
    return fcntl(fd, F_SETFL, 0) == 0;
}

bool read_all(int fd, void *buffer, size_t bytes)
{
    auto *p = static_cast<uint8_t *>(buffer);
    while (bytes) {
        auto n = recv(fd, p, bytes, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes -= n;
        p += n;
    }
    return true;
}

const char *settings_error()
{
    obs_video_info vi{};
    obs_audio_info ai{};
    if (!obs_get_video_info(&vi) || vi.colorspace != VIDEO_CS_2100_PQ ||
        (vi.output_format != VIDEO_FORMAT_P010 && vi.output_format != VIDEO_FORMAT_I010 &&
         vi.output_format != VIDEO_FORMAT_I210 && vi.output_format != VIDEO_FORMAT_I412))
        return "Set OBS video to 10-bit HDR (P010, Rec. 2100 PQ).";
    if (!obs_get_audio_info(&ai) || ai.speakers != SPEAKERS_7POINT1)
        return "Set OBS audio channels to 7.1 before receiving.";
    return nullptr;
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

class Receiver {
    obs_source_t *source;
    std::mutex lock;
    std::condition_variable changed;
    Endpoint ep;
    bool shown = false, active = false, exiting = false, refresh = false;
    const char *incompatible = nullptr;
    std::string status;
    enum class Phase { Offline, Receiving, Blocked, Requested, Running };
    Phase phase = Phase::Offline;
    using Clock = std::chrono::steady_clock;
    Clock::time_point requested{};
    std::string speed_result = "No speed test yet.";
    uint64_t generation = 0;
    int socket_fd = -1;
    std::thread worker;

    bool testing_locked() const
    {
        return phase == Phase::Requested || phase == Phase::Running;
    }

    bool speed_available_locked() const
    {
        return phase == Phase::Receiving || phase == Phase::Blocked;
    }

    void disconnected_locked()
    {
        if (testing_locked()) speed_result = "Incomplete. Test interrupted.";
        phase = Phase::Offline;
        refresh = true;
    }

    // Only the worker closes the descriptor. Stop commands invalidate any
    // pending connection and interrupt blocking reads without joining on tick.
    void reset_locked()
    {
        ++generation;
        if (socket_fd >= 0) shutdown(socket_fd, SHUT_RDWR);
        disconnected_locked();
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
        std::vector<uint8_t> buffer(1024 * 1024);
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
                refresh = true;
                if (stats.elapsed == stats.duration) {
                    phase = Phase::Offline;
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

    std::string receive(int fd, uint64_t session)
    {
        obs_source_frame video{};
        video.trc = VIDEO_TRC_PQ;
        obs_source_audio audio{};
        audio.samples_per_sec = fr::sample_rate;
        audio.speakers = SPEAKERS_7POINT1;
        audio.format = AUDIO_FORMAT_FLOAT;
        std::vector<uint8_t> data;
        std::vector<uint16_t> p010;
        uint32_t fps = 0;
        for (;;) {
            fr::Header header{};
            if (!read_all(fd, &header, sizeof header)) return "Connection lost. Retrying.";
            if (!fr::valid(header)) return "Invalid media header. Connection closed.";
            if (header.type == fr::Speed) return measure(fd, session);
            if (data.size() < header.size) data.resize(header.size);
            if (!read_all(fd, data.data(), header.size)) return "Incomplete packet. Retrying.";
            {
                std::lock_guard guard(lock);
                if (generation != session) return {};
                if (phase == Phase::Requested && Clock::now() - requested > 5s)
                    return "Speed test not acknowledged. Reconnecting.";
            }
            if (header.type == fr::Error || header.type == fr::Blocked) {
                std::string code(data.begin(), data.begin() + header.size);
                for (char &c : code)
                    if (c < 32 || c > 126 || c == '<' || c == '>' || c == '&') c = '?';
                if (header.type == fr::Error) return "Sender error: " + code;
                // Budget failures pause media but keep the control channel
                // open. Repeated notices can cross a pending test request.
                if (fps) {
                    obs_source_output_video(source, nullptr);
                    fps = 0;
                }
                std::lock_guard guard(lock);
                if (generation != session) return {};
                if (!testing_locked()) {
                    phase = Phase::Blocked;
                    report_locked("Connected. Media blocked: " + code);
                }
                continue;
            }
            // libobs copies both planes synchronously. Keep both timestamps
            // on the same sender clock so packet arrival jitter cannot skew A/V.
            if (header.type == fr::Video || header.type == fr::Packed) {
                const bool packed = header.type == fr::Packed;
                const auto format = packed ? VIDEO_FORMAT_P010 : VIDEO_FORMAT_V210;
                if (video.width != header.width || video.height != header.height ||
                    video.format != format || fps != header.fps) {
                    video.width = header.width;
                    video.height = header.height;
                    video.format = format;
                    fps = header.fps;
                    if (!video_format_get_parameters_for_format(VIDEO_CS_2100_PQ, VIDEO_RANGE_PARTIAL,
                            format, video.color_matrix, video.color_range_min, video.color_range_max))
                        return "PQ color parameters unavailable.";
                    std::lock_guard guard(lock);
                    if (generation != session) return {};
                    if (!testing_locked()) {
                        phase = Phase::Receiving;
                        report_locked("Receiving " + std::to_string(video.width) + "x" +
                            std::to_string(video.height) + " " + std::to_string(fps) +
                            (packed ? " fps PQ 4:2:0 (P010)" : " fps PQ 4:2:2 (v210)"));
                    }
                }
                if (packed) {
                    fr::unpack(data.data(), video.width, video.height, p010);
                    size_t pixels = size_t(video.width) * video.height;
                    if (p010.size() != pixels + pixels / 2) return "Invalid packed video.";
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
                obs_source_output_video(source, &video);
            } else {
                audio.data[0] = data.data();
                audio.frames = header.frames;
                audio.timestamp = header.timestamp;
                obs_source_output_audio(source, &audio);
            }
        }
    }

    void run()
    {
        std::unique_lock guard(lock);
        while (true) {
            changed.wait(guard, [&] { return exiting || (shown && active && ep.valid() && !incompatible); });
            if (exiting) return;
            const auto session = generation;
            const auto target = ep;
            const int fd = socket_fd = socket(AF_INET, SOCK_STREAM, 0);
            guard.unlock();
            unsigned index = interface_for(target);
            std::string result = index ? "Connection failed. Retrying." : "Check local interface and sender subnet.";
            if (fd >= 0 && index && dial(fd, target, index)) {
                guard.lock();
                bool current = generation == session;
                guard.unlock();
                constexpr size_t length = sizeof(fr::hello) - 1;
                if (current && send(fd, fr::hello, length, 0) == length) {
                    try {
                        result = receive(fd, session);
                    } catch (const std::bad_alloc &) {
                        result = "Insufficient memory for media.";
                    }
                }
            }
            guard.lock();
            socket_fd = -1;
            disconnected_locked();
            if (fd >= 0) close(fd);
            guard.unlock();
            obs_source_output_video(source, nullptr);
            guard.lock();
            if (generation == session) {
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
        Endpoint next{address(obs_data_get_string(settings, "local")),
                      address(obs_data_get_string(settings, "sender"))};
        std::lock_guard guard(lock);
        if (ep != next) {
            ep = next;
            reset_locked();
            speed_result = "No speed test yet.";
        }
    }

    void visibility(bool visible)
    {
        std::lock_guard guard(lock);
        shown = visible;
        incompatible = visible ? settings_error() : nullptr;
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

    void tick()
    {
        {
            std::lock_guard guard(lock);
            if (shown) {
                if (auto error = settings_error(); error != incompatible) {
                    incompatible = error;
                    reset_locked();
                }
            }
            if (!refresh) return;
            refresh = false;
        }
        obs_source_update_properties(source);
    }

    bool speed_clicked(bool cancel)
    {
        std::lock_guard guard(lock);
        if (cancel) {
            if (!testing_locked()) return false;
            reset_locked();
            speed_result = "Incomplete. Test cancelled.";
            return true;
        }
        if (!speed_available_locked() || socket_fd < 0) return false;
        // One byte on the existing stream. Never block the OBS UI on I/O.
        if (send(socket_fd, "B", 1, MSG_DONTWAIT) != 1) {
            reset_locked();
            speed_result = "Incomplete. Could not request speed test.";
            return false;
        }
        phase = Phase::Requested;
        requested = Clock::now();
        speed_result = "Waiting for sender to pause media.";
        refresh = true;
        return true;
    }

    struct Display {
        std::string message = "Configure endpoints";
        std::string speed;
        bool receiving = false;
        bool testing = false;
        bool can_start = false;
    };

    Display display()
    {
        std::lock_guard guard(lock);
        Display out{status, speed_result, phase == Phase::Receiving, testing_locked(), speed_available_locked()};
        if (!ep.valid()) out.message = "Enter the two private IPv4 addresses on the dedicated network.";
        else if (incompatible) out.message = incompatible;
        else if (!shown || !active) out.message = "Inactive. Connection stopped.";
        else if (status.empty()) out.message = "Connecting";
        return out;
    }
};

obs_properties_t *properties(void *context)
{
    auto *props = obs_properties_create();
    // Avoid connecting to an unintended, partially typed IPv4 address.
    obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);
    obs_properties_add_text(props, "local", "Local IPv4 (Mac)", OBS_TEXT_DEFAULT);
    obs_properties_add_text(props, "sender", "Sender IPv4 (Windows)", OBS_TEXT_DEFAULT);
    auto state = context ? static_cast<Receiver *>(context)->display() : Receiver::Display{};
    auto *info = obs_properties_add_text(props, "status", state.message.c_str(), OBS_TEXT_INFO);
    obs_property_text_set_info_word_wrap(info, true);
    if (!state.receiving && !state.testing) obs_property_text_set_info_type(info, OBS_TEXT_INFO_WARNING);
    auto *warning = obs_properties_add_text(props, "speed_warning",
        "The 180-second speed test interrupts video and audio, including in recordings. "
        "Test traffic may exceed the configured bandwidth limit.", OBS_TEXT_INFO);
    obs_property_text_set_info_type(warning, OBS_TEXT_INFO_WARNING);
    obs_property_text_set_info_word_wrap(warning, true);
    auto start = [](obs_properties_t *, obs_property_t *, void *data) {
        return data && static_cast<Receiver *>(data)->speed_clicked(false);
    };
    auto cancel = [](obs_properties_t *, obs_property_t *, void *data) {
        return data && static_cast<Receiver *>(data)->speed_clicked(true);
    };
    auto *button = obs_properties_add_button2(props, "speed",
        state.testing ? "Cancel speed test" : "Start 180-second speed test",
        state.testing ? +cancel : +start, context);
    obs_property_set_enabled(button, state.can_start || state.testing);
    auto *result = obs_properties_add_text(props, "speed_result", state.speed.c_str(), OBS_TEXT_INFO);
    obs_property_text_set_info_word_wrap(result, true);
    return props;
}
} // namespace

bool obs_module_load()
{
    obs_source_info info{};
    info.id = "framerelay";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = [](void *) { return "FrameRelay"; };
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
    return true;
}
