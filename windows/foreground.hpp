#pragma once
#include <windows.h>
#include "geometry.hpp"
namespace automatic {
struct Observation {
    Scene scene;
    HWND window{};
    DWORD pid{};
};
Observation observe(bool initial);
std::optional<bool> still_full(HWND window, DWORD pid);
} // namespace automatic
