#pragma once
#include <windows.h>
#include "readback_retry.hpp"

namespace fr::readback {
// AC-081. One short wait. A failure only means the caller continues early
// or late, so it is reported instead of thrown.
inline DelayState pause_timer(HANDLE handle,uint64_t ns,bool longer) noexcept {
    if (!handle) return DelayState::failed;
    LARGE_INTEGER delay{};
    delay.QuadPart = -static_cast<long long>((ns+99)/100);
    if (!SetWaitableTimer(handle,&delay,0,nullptr,nullptr,FALSE)) return DelayState::failed;
    const auto result=WaitForSingleObject(handle,timeout_ms(ns,longer));
    if (result==WAIT_OBJECT_0) return DelayState::waited;
    CancelWaitableTimer(handle);
    return result==WAIT_TIMEOUT ? DelayState::timed_out : DelayState::failed;
}
} // namespace fr::readback
