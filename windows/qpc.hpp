#pragma once
// AC-080. The sender's scheduling clock, shared with the capture so that both
// can compare times directly. Include after winsock2.h where that is needed.
#include <windows.h>
#include <cstdint>

namespace fr {
inline uint64_t qpc_ns() noexcept {
    static const uint64_t frequency = []{
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); return uint64_t(f.QuadPart);
    }();
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    const uint64_t ticks = t.QuadPart;
    return (ticks/frequency)*1'000'000'000+(ticks%frequency)*1'000'000'000/frequency;
}
} // namespace fr
