#include "foreground.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <string_view>


namespace automatic {
namespace {

// Thread-scoped per-monitor-v2 awareness so all geometry is in physical pixels.
class DpiScope {
public:
    DpiScope() noexcept
        : prev_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~DpiScope() {
        if (prev_) SetThreadDpiAwarenessContext(prev_);
    }
    DpiScope(const DpiScope&) = delete;
    DpiScope& operator=(const DpiScope&) = delete;

    [[nodiscard]] bool ok() const noexcept {
        return prev_ != nullptr ||
               AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                            DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

private:
    DPI_AWARENESS_CONTEXT prev_;
};

enum class Fill { Yes, No, Fail };

// Shell surfaces counted as "desktop".
constexpr std::array<std::wstring_view, 3> kDesktopClasses{
    L"Progman", L"WorkerW", L"Shell_TrayWnd"};

// Task switcher, Start/search/notification flyouts, menus, tooltips, secondary taskbar.
constexpr std::array<std::wstring_view, 10> kTransientClasses{
    L"MultitaskingViewFrame",            // Win10 Alt+Tab / Task View
    L"XamlExplorerHostIslandWindow",     // Win11 Alt+Tab / Task View / snap
    L"TaskSwitcherWnd",                  // classic Alt+Tab
    L"Windows.UI.Core.CoreWindow",       // Start, search, action center, toasts
    L"NotifyIconOverflowWindow",
    L"TopLevelWindowForOverflowXamlIsland",
    L"Shell_SecondaryTrayWnd",
    L"#32768",                           // menu
    L"tooltips_class32",
    L"LockScreenBackstopFrame"};

template <std::size_t N>
bool in(const std::array<std::wstring_view, N>& set, std::wstring_view s) noexcept {
    return std::find(set.begin(), set.end(), s) != set.end();
}

bool cloaked(HWND w) noexcept {
    DWORD c = 0;
    return SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &c, sizeof c)) && c != 0;
}

bool primary_rect(RECT& out) noexcept {
    const HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    if (!mon || !GetMonitorInfoW(mon, &mi) || !(mi.dwFlags & MONITORINFOF_PRIMARY)) return false;
    out = mi.rcMonitor;
    return true;
}

// Client area in physical screen coordinates exactly fills the primary monitor,
// excluding ordinary captioned maximized windows (e.g. autohide taskbar).
Fill fills_primary(HWND w) noexcept {
    RECT mon{};
    if (!primary_rect(mon)) return Fill::Fail;
    const auto source=MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST);
    if (!source) return Fill::Fail;
    if (source!=MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) return Fill::No;

    RECT rc{};
    if (!GetClientRect(w, &rc)) return Fill::Fail;
    POINT a{rc.left, rc.top}, b{rc.right, rc.bottom};
    if (!ClientToScreen(w, &a) || !ClientToScreen(w, &b)) return Fill::Fail;

    const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
    if (IsZoomed(w) && (style & WS_CAPTION) == WS_CAPTION) return Fill::No;

    // Normalise for RTL-mirrored windows.
    const bool hit = covers(std::min(a.x, b.x), std::min(a.y, b.y),
                            std::max(a.x, b.x), std::max(a.y, b.y),
                            mon.left, mon.top, mon.right, mon.bottom);
    return hit ? Fill::Yes : Fill::No;
}

Observation classify(HWND fg,bool scanning=false) {
    if (!fg) return {Scene::Uncertain};

    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(fg, &pid);
    if (!tid || !pid) return {Scene::Uncertain};

    wchar_t buf[256];
    const int len = GetClassNameW(fg, buf, static_cast<int>(std::size(buf)));
    if (len <= 0) return {Scene::Uncertain};
    const std::wstring_view cls(buf, static_cast<std::size_t>(len));

    if (cls == L"ForegroundStaging") return {Scene::Ignore, fg, pid};
    if (scanning && cls==L"Shell_TrayWnd") return {Scene::Ignore,fg,pid};
    // Explorer's wallpaper may span monitors. Clicking it on the secondary
    // screen cannot dislodge an intact primary app. Show Desktop minimizes
    // the app, which is independently detected by still_full().
    if (fg == GetShellWindow() || in(kDesktopClasses, cls))
        return {scanning ? Scene::Desktop : Scene::Ignore, fg, pid};
    if (in(kTransientClasses, cls)) return {Scene::Ignore, fg, pid};

    const auto monitor=MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    if (!monitor) return {Scene::Uncertain,fg,pid};
    if (monitor!=MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY))
        return {Scene::Ignore,fg,pid};
    if (IsIconic(fg)) return {Scene::Desktop, fg, pid};
    if (!IsWindowVisible(fg) || cloaked(fg)) return {Scene::Uncertain, fg, pid};

    // Non-activating / click-through overlays (crosshairs, HUDs) and tool windows.
    const LONG_PTR ex = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if ((ex & WS_EX_NOACTIVATE) ||
        ((ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT)) ||
        ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)))
        return {Scene::Ignore, fg, pid};

    GUITHREADINFO gti{};
    gti.cbSize = sizeof gti;
    if (GetGUIThreadInfo(tid, &gti)) {
        if (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE))
            return {Scene::Ignore, fg, pid};
    }

    switch (fills_primary(fg)) {
    case Fill::Yes:  return {Scene::Fullscreen, fg, pid};
    case Fill::Fail: return {Scene::Uncertain, fg, pid};
    case Fill::No:   break;
    }

    // Owned popups/dialogs are transient relative to their owner.
    if (GetWindow(fg, GW_OWNER)) return {Scene::Ignore, fg, pid};
    return {Scene::Desktop, fg, pid};
}

} // namespace

Observation observe(bool initial) {
    const DpiScope dpi;
    if (!dpi.ok()) return {Scene::Uncertain};
    const auto focus=classify(GetForegroundWindow());
    if (!initial || (focus.scene!=Scene::Ignore && focus.scene!=Scene::Uncertain)) return focus;

    // Starting a connection with focus elsewhere has no previous primary
    // source to retain. Resolve the top visible primary app once. Do not
    // collect window metadata or enumerate processes.
    HWND w=GetTopWindow(nullptr);
    for (int i=0; w && i<512; ++i,w=GetWindow(w,GW_HWNDNEXT)) {
        if (!IsWindowVisible(w) || IsIconic(w) || cloaked(w) ||
            MonitorFromWindow(w,MONITOR_DEFAULTTONULL)!=
                MonitorFromPoint({0,0},MONITOR_DEFAULTTOPRIMARY))
            continue;
        const auto candidate=classify(w,true);
        if (candidate.scene==Scene::Desktop || candidate.scene==Scene::Fullscreen) return candidate;
        if (candidate.scene==Scene::Uncertain) return candidate;
    }
    return {Scene::Uncertain};
}

std::optional<bool> still_full(HWND window, DWORD pid) {
    if (!window || !pid || !IsWindow(window)) return false;
    const DpiScope dpi;
    if (!dpi.ok()) return std::nullopt;

    DWORD owner = 0;
    if (!GetWindowThreadProcessId(window, &owner)) return std::nullopt;
    if (owner!=pid || IsIconic(window) || !IsWindowVisible(window) || cloaked(window)) return false;
    switch (fills_primary(window)) {
    case Fill::Yes: return true;
    case Fill::No: return false;
    default: return std::nullopt;
    }
}

} // namespace automatic
