// Exercise the same high-resolution timer used by the sender, without capture.
#include <windows.h>
#include "../windows/readback_timer.hpp"
#include <iostream>

int main() {
    using namespace fr::readback;
    if (pause_timer(nullptr, 4'000'000, true) != DelayState::failed) return 1;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!timer) return 2;
    // A single wait can time out on a busy runner. Require a signal on at
    // least one independent attempt per target, without asserting wall time.
    for (bool extended : {false, true}) {
        const uint64_t ns = extended ? 4'000'000 : 1'000'000;
        auto result = DelayState::timed_out;
        for (int i=0; i<5 && result==DelayState::timed_out; ++i)
            result = pause_timer(timer, ns, extended);
        std::cout << "Target ns " << ns << ", state " << static_cast<int>(result) << '\n';
        if (result != DelayState::waited) {
            CloseHandle(timer);
            return 3;
        }
    }
    CloseHandle(timer);
}
