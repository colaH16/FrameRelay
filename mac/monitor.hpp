#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace fr::monitor {
struct Source {
    uint64_t id{}; // Process-local instance, never reused on reload.
    std::string name;
};

struct Snapshot {
    uint64_t id{}, session{}, token{};
    std::string status, sender, receiver, capture, mode, priority, buffers;
    std::string target, received, mbps, skipped, reconnects, error;
    std::string trace; // Includes Rows and Lost if available.
    bool split{}, queues{}, recording{}, can_start{};
    unsigned video{}, video_limit{};
    double audio_ms{}, audio_limit_ms{};
};

std::vector<Source> sources();
Snapshot read(uint64_t id); // Missing source returns id zero.
bool diagnostic(uint64_t id, uint64_t session, uint64_t token, bool start);
void install() noexcept;
void shutdown() noexcept;
} // namespace fr::monitor
