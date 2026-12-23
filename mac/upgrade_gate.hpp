#pragma once
#include <sys/types.h>

namespace fr::upgrade {

// wait: two successive idle observations of the same process, or no OBS.
// verify: only actual exit can let Homebrew remove the plugin.
class Gate {
public:
    enum class State { closed, unknown, idle };
    explicit Gate(bool verify) noexcept : verify_(verify) {}

    bool ready(State state, pid_t pid) noexcept
    {
        const bool idle = state == State::idle && pid > 0;
        const bool stable = idle && pid == previous_;
        previous_ = idle ? pid : -1;
        return state == State::closed || (!verify_ && stable);
    }

private:
    const bool verify_;
    pid_t previous_ = -1;
};

} // namespace fr::upgrade
