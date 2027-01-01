#pragma once
// AC-176/177. Portable bookkeeping of the two one-shot reconnect requests.
#include <cstdint>
#include <utility>

namespace fr {
// Shorter than the receiver's limit, so that the sender's answer normally wins.
inline constexpr uint64_t restart_limit_ns=5'000'000'000ULL;

// One accepted request of one medium. finish() hands out the id exactly once,
// so that it gets a single final answer.
struct Restart {
    uint32_t id=0;
    uint64_t deadline=0;
    explicit operator bool() const noexcept { return id!=0; }
    void begin(uint32_t request,uint64_t ns) noexcept {
        id=request;
        deadline=ns+restart_limit_ns;
    }
    bool expired(uint64_t ns) const noexcept { return id && ns>=deadline; }
    uint32_t finish() noexcept { return std::exchange(id,0u); }
};

// Audio generations of one connection. A new pump may count from its start
// again, but the peer must see a change whenever the stream was reopened.
// Zero means that none is known yet and never comes back.
class AudioEpoch {
    uint32_t local=0, wire=0;
public:
    void replaced() noexcept { local=0; }
    uint32_t update(uint32_t value) noexcept {
        if (value && value!=local) {
            local=value;
            if (!++wire) wire=1;
        }
        return wire;
    }
};
} // namespace fr
