#pragma once
#include <windows.h>
#include <memory>
#include <type_traits>
#include "resource.h"

namespace fr {
struct IconDeleter {
    void operator()(HICON handle) const noexcept { DestroyIcon(handle); }
};
using UniqueIcon = std::unique_ptr<std::remove_pointer_t<HICON>, IconDeleter>;

// No LR_SHARED: its cache ignores the requested size. The caller owns the result.
inline UniqueIcon load_app_icon(HINSTANCE module, int cx_metric, int cy_metric) {
    return UniqueIcon{static_cast<HICON>(LoadImageW(
        module, MAKEINTRESOURCEW(IDI_FRAMERELAY), IMAGE_ICON,
        GetSystemMetrics(cx_metric), GetSystemMetrics(cy_metric), LR_DEFAULTCOLOR))};
}
}
