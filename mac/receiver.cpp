// FrameRelay adapts xObsBeam's asynchronous media input model.
// Copyright (c) 2023-2024 YorVeX. See LICENSE-Beam.
#include "../common/wire.hpp"
#include <obs-module.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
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

class Receiver {
    obs_source_t *source;
    std::mutex lock;
    std::condition_variable changed;
    Endpoint ep;
    bool shown = false, active = false, exiting = false, refresh = false;
    const char *incompatible = nullptr;
    std::string status;
    uint64_t generation = 0;
    int socket_fd = -1;
    std::thread worker;

    // Only the worker closes the descriptor. Stop commands invalidate any
    // pending connection and interrupt blocking reads without joining on tick.
    void reset_locked()
    {
        ++generation;
        if (socket_fd >= 0) shutdown(socket_fd, SHUT_RDWR);
        status.clear();
        refresh = true;
        changed.notify_one();
    }

    void report_locked(const std::string &message)
    {
        if (status == message) return;
        status = message;
        refresh = true;
        blog(LOG_INFO, "[FrameRelay] %s", status.c_str());
    }

    std::string receive(int fd, uint64_t session)
    {
        obs_source_frame video{};
        video.format = VIDEO_FORMAT_V210;
        video.trc = VIDEO_TRC_PQ;
        if (!video_format_get_parameters_for_format(VIDEO_CS_2100_PQ, VIDEO_RANGE_PARTIAL,
                video.format, video.color_matrix, video.color_range_min, video.color_range_max))
            return "PQ color parameters unavailable.";
        obs_source_audio audio{};
        audio.samples_per_sec = fr::sample_rate;
        audio.speakers = SPEAKERS_7POINT1;
        audio.format = AUDIO_FORMAT_FLOAT;
        std::vector<uint8_t> data;
        bool started = false;
        for (;;) {
            fr::Header header{};
            if (!read_all(fd, &header, sizeof header)) return "Connection lost. Retrying.";
            if (!fr::valid(header)) return "Invalid media header. Connection closed.";
            if (data.size() < header.size) data.resize(header.size);
            if (!read_all(fd, data.data(), header.size)) return "Incomplete packet. Retrying.";
            if (header.type == fr::Error) {
                std::string code(data.begin(), data.begin() + header.size);
                for (char &c : code)
                    if (c < 32 || c > 126 || c == '<' || c == '>' || c == '&') c = '?';
                return "Sender error: " + code;
            }
            {
                std::lock_guard guard(lock);
                if (generation != session) return {};
                if (!started) report_locked("Receiving");
                started = true;
            }
            // libobs copies both planes synchronously. Keep both timestamps
            // on the same sender clock so packet arrival jitter cannot skew A/V.
            if (header.type == fr::Video) {
                video.data[0] = data.data();
                video.width = header.width;
                video.height = header.height;
                video.linesize[0] = fr::stride(header.width);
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

    std::string description()
    {
        std::lock_guard guard(lock);
        if (!ep.valid()) return "Enter the two private IPv4 addresses on the dedicated network.";
        if (incompatible) return incompatible;
        if (!shown || !active) return "Inactive. Connection stopped.";
        return status.empty() ? "Connecting" : status;
    }
};

obs_properties_t *properties(void *context)
{
    auto *props = obs_properties_create();
    // Avoid connecting to an unintended, partially typed IPv4 address.
    obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);
    obs_properties_add_text(props, "local", "Local IPv4 (Mac)", OBS_TEXT_DEFAULT);
    obs_properties_add_text(props, "sender", "Sender IPv4 (Windows)", OBS_TEXT_DEFAULT);
    std::string message = context ? static_cast<Receiver *>(context)->description() : "Configure endpoints";
    auto *info = obs_properties_add_text(props, "status", message.c_str(), OBS_TEXT_INFO);
    obs_property_text_set_info_word_wrap(info, true);
    if (message != "Receiving") obs_property_text_set_info_type(info, OBS_TEXT_INFO_WARNING);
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
