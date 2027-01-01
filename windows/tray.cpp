#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ktmw32.h>
#include <shellapi.h>

#include "../common/wire.hpp"
#include "../common/handshake.hpp"
#include "app_icon.hpp"
#include "devices.hpp"
#include "rates.hpp"
#include "listener.hpp"
#include "startup.hpp"
#include "profile_writer.hpp"
#include "wgc_trial.hpp"
#include "readback_retry.hpp"
#include "early_submit.hpp"
#include "send_buffer.hpp"

#include <atomic>
#include <chrono>
#include <cwchar>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

int self_test();
int compression_main(const wchar_t* args) noexcept;

namespace {
// AC-010. The label belongs to this running binary, even if the EXE on
// disk was replaced. Keep the protocol label tied to the actual greeting.
static_assert(std::string_view(fr::hello) == "FrameRelay/3\n");
static_assert(std::string_view(fr::hello4) == "FrameRelay/4\n");
static_assert(std::string_view(fr::hello5) == "FrameRelay/5\n");
static_assert(std::string_view(fr::hello6) == "FrameRelay/6\n");
static_assert(std::string_view(fr::hello8) == "FrameRelay/8\n");
constexpr wchar_t title[] = L"FrameRelay  " FR_VERSION "  ·  Build " FR_BUILD "  ·  Protocol 8/7/6/5/4/3";
constexpr wchar_t registry[] = L"Software\\FrameRelay";
constexpr UINT tray_event = WM_APP + 1;
constexpr UINT update_status = WM_APP + 2;
constexpr UINT devices_ready = WM_APP + 3;
constexpr UINT rates_changed = WM_APP + 4;
constexpr int save_id = 101;
constexpr int edit_id = 102;
constexpr int quit_id = 103;
constexpr int startup_id = 104;
constexpr int capture_id = 105;

std::atomic<HWND> window;
std::mutex status_lock;
std::wstring current = L"Configure both endpoints to enable capture.";
std::wstring buffer_state; // Empty unless --send-buffer-mib was given.
// Owned by the UI. The worker gets a shared reference, never the override.
fr::Binding listening;
uint16_t port_override = 0;
std::jthread worker;
HWND local_edit, peer_edit, port_edit, port_note, mbps_edit, fps_edit, details, monitor_text, playback_text;
HWND startup_check, capture_check;
std::wstring monitor_result, playback_result;
std::jthread inspector;
bool inspecting = false;
UINT taskbar_created;
NOTIFYICONDATAW icon{};

std::wstring message()
{
    std::lock_guard guard(status_lock);
    return current;
}

std::wstring buffer_message()
{
    std::lock_guard guard(status_lock);
    return buffer_state;
}

// Parse complete ASCII decimal fields. Reject overflow before it can wrap,
// including pasted data and edits made outside the application.
uint32_t positive(std::wstring_view input, uint32_t limit)
{
    uint32_t result = 0;
    for (const wchar_t c : input) {
        if (c < L'0' || c > L'9')
            return 0;
        result = result * 10 + static_cast<uint32_t>(c - L'0');
        if (result > limit)
            return 0;
    }
    return result;
}

// Endpoints stays byte-compatible with Build 36. Never append fields that
// would make a downgrade forget the configured addresses or saved port.
enum class Write { endpoints, cursors, both };

struct Settings {
    std::wstring local, peer;
    uint32_t mbps = 8000;
    uint32_t fps = 60;
    // AC-024/025. Use app capture for fullscreen and borderless windows.
    // On by default, including for records saved before the option existed.
    bool app_capture = true;
    uint16_t port = fr::port;
    uint32_t cursors = SenderRates::default_cursors;

    uint16_t effective_port() const { return port_override ? port_override : port; }

    sockaddr_in address(const std::wstring& ip) const
    {
        sockaddr_in result{};
        result.sin_family = AF_INET;
        result.sin_port = htons(effective_port());
        InetPtonW(AF_INET, ip.c_str(), &result.sin_addr); // Already checked by valid().
        return result;
    }

    bool rates(std::wstring_view bandwidth, std::wstring_view rate)
    {
        const auto new_mbps = positive(bandwidth, 100000);
        const auto new_fps = positive(rate, 240);
        if (!new_mbps || !new_fps)
            return false;
        mbps = new_mbps;
        fps = new_fps;
        return true;
    }

    bool valid() const
    {
        IN_ADDR a{}, b{};
        return fr::valid_port(port) && InetPtonW(AF_INET, local.c_str(), &a) == 1 &&
               InetPtonW(AF_INET, peer.c_str(), &b) == 1 &&
               fr::private_ip(ntohl(a.s_addr)) && fr::private_ip(ntohl(b.s_addr)) &&
               a.s_addr != b.s_addr && ntohl(a.s_addr) != INADDR_LOOPBACK &&
               ntohl(b.s_addr) != INADDR_LOOPBACK;
    }

    // "local peer mbps fps flag port", flag "1" (app capture) or "0" (desktop).
    std::wstring encode() const
    {
        return local + L" " + peer + L" " + std::to_wstring(mbps) + L" " +
               std::to_wstring(fps) + (app_capture ? L" 1 " : L" 0 ") + std::to_wstring(port);
    }

    bool save(Write fields) const
    {
        const auto joined = encode();
        // A single-value edit needs no transaction service. A combined
        // protocol 7 edit must commit both values or neither, including if
        // opening the transaction or either individual write fails.
        HANDLE tx = nullptr;
        HKEY key{};
        if (fields == Write::both) {
            tx = CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr);
            if (tx == INVALID_HANDLE_VALUE) return false;
            if (RegOpenKeyTransactedW(HKEY_CURRENT_USER, registry, 0, KEY_SET_VALUE,
                                      &key, tx, nullptr) != ERROR_SUCCESS) {
                CloseHandle(tx);
                return false;
            }
        } else if (RegCreateKeyExW(HKEY_CURRENT_USER, registry, 0, nullptr, 0, KEY_SET_VALUE,
                                   nullptr, &key, nullptr) != ERROR_SUCCESS) {
            return false;
        }
        bool ok = true;
        if (fields != Write::cursors)
            ok = RegSetValueExW(key, L"Endpoints", 0, REG_SZ,
                                reinterpret_cast<const BYTE*>(joined.c_str()),
                                static_cast<DWORD>((joined.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
        if (ok && fields != Write::endpoints)
            ok = RegSetValueExW(key, L"Cursors", 0, REG_DWORD,
                                reinterpret_cast<const BYTE*>(&cursors), sizeof(cursors)) == ERROR_SUCCESS;
        RegCloseKey(key);
        if (tx) {
            ok = ok && CommitTransaction(tx);
            if (!ok) RollbackTransaction(tx);
            CloseHandle(tx);
        }
        return ok;
    }

    static Settings decode(std::wstring_view text)
    {
        const auto first = text.find(L' ');
        if (first == text.npos || !first)
            return {};
        Settings saved;
        saved.local = text.substr(0, first);
        text.remove_prefix(first + 1);
        const auto second = text.find(L' ');
        saved.peer = text.substr(0, second);
        if (second == text.npos)
            return saved; // Legacy address-only pair uses the defaults.
        text.remove_prefix(second + 1);
        const auto split = text.find(L' ');
        if (split == text.npos)
            return {};
        const auto bandwidth = text.substr(0, split);
        text.remove_prefix(split + 1);
        const auto flag = text.find(L' ');
        if (!saved.rates(bandwidth, text.substr(0, flag)))
            return {};
        if (flag == text.npos)
            return saved; // Legacy record without the option: app capture on.
        text.remove_prefix(flag + 1);
        const auto split_port = text.find(L' ');
        const auto option = text.substr(0, split_port);
        if (split_port != text.npos) {
            saved.port = fr::parse_port(text.substr(split_port + 1));
            if (!saved.port) return {}; // Only a missing field gets the new default.
        }
        if (option == L"1")
            saved.app_capture = true;
        else if (option == L"0")
            saved.app_capture = false;
        else
            return {};
        return saved;
    }

    // Decodes and validates one stored record; anything else reads as unset.
    static Settings checked(std::wstring_view text)
    {
        const auto saved = decode(text);
        return saved.valid() ? saved : Settings{};
    }

    static Settings load()
    {
        wchar_t buffer[64]{};
        DWORD bytes = sizeof buffer;
        Settings saved;
        if (RegGetValueW(HKEY_CURRENT_USER, registry, L"Endpoints", RRF_RT_REG_SZ,
                         nullptr, buffer, &bytes) == ERROR_SUCCESS &&
            bytes == (std::wcslen(buffer) + 1) * sizeof(wchar_t))
            saved = checked(buffer);
        // A missing or malformed cursor preference must not disable media.
        DWORD flags{};
        bytes = sizeof(flags);
        if (RegGetValueW(HKEY_CURRENT_USER, registry, L"Cursors", RRF_RT_REG_DWORD,
                         nullptr, &flags, &bytes) == ERROR_SUCCESS && bytes == sizeof(flags) && flags <= 3)
            saved.cursors = flags;
        return saved;
    }

    bool same(const Settings& other) const
    {
        return local == other.local && peer == other.peer && mbps == other.mbps &&
               fps == other.fps && app_capture == other.app_capture && port == other.port &&
               cursors == other.cursors;
    }
};

// AC-014/016. One lock guards the active pair, its revision and the
// invalidation of the worker that may still apply remote changes. It is held
// only for short persistence calls, never across a dialog or a thread join.
std::mutex rates_lock;
Settings active;
uint32_t revision = 0;

// Persistence is swappable so --self-test never touches HKCU.
struct Persistence {
    bool (*save)(const Settings&, Write);
    Settings (*load)();
};
Persistence store{[](const Settings& pair, Write fields) { return pair.save(fields); }, &Settings::load};
decltype(&serve) sender = &serve;

// UI-thread view of what the open window displayed.
uint32_t shown_revision = 0;
std::wstring shown_mbps, shown_fps;
bool shown_capture = true;

enum class Commit { saved, stale, failed };

// Local save. Persist, publish and invalidate the previous worker under one
// lock, so a remote save either finished first (and bumped the revision this
// edit was based on) or sees its stop token set. The caller joins later,
// without the lock, so a server thread waiting here cannot deadlock.
Commit commit_local(Settings pair, uint32_t seen)
{
    std::lock_guard guard(rates_lock);
    if (revision != seen)
        return Commit::stale;
    // The local form has no cursor edits. Keep the latest committed flags,
    // even after a remote refresh while the window was open.
    pair.cursors = store.load().cursors;
    if (revision && pair.cursors != active.cursors)
        return Commit::failed;
    if (!store.save(pair, Write::endpoints))
        return Commit::failed;
    if (!active.same(pair))
        ++revision;
    active = std::move(pair);
    if (worker.joinable())
        worker.request_stop();
    return Commit::saved;
}

std::wstring field_text(HWND field)
{
    wchar_t value[64]{};
    GetWindowTextW(field, value, 64);
    return value;
}

bool capture_checked()
{
    return SendMessageW(capture_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

void show_rates(uint32_t mbps, uint32_t fps, bool app_capture, uint32_t rev)
{
    shown_mbps = std::to_wstring(mbps);
    shown_fps = std::to_wstring(fps);
    shown_capture = app_capture;
    shown_revision = rev;
    SetWindowTextW(mbps_edit, shown_mbps.c_str());
    SetWindowTextW(fps_edit, shown_fps.c_str());
    SendMessageW(capture_check, BM_SETCHECK, app_capture ? BST_CHECKED : BST_UNCHECKED, 0);
}

void settings(HWND hwnd);

// AC-019. Local only: the checkbox reflects the Startup folder, and a click
// applies at once without touching the edit fields or the running sender.
void show_startup()
{
    startup::Place at;
    const auto state = startup::real_place(at) ? startup::scan(at) : startup::Scan{};
    const bool on = state.on();
    SetWindowTextW(startup_check, state.disabled ?
        L"Start at sign-in shortcut (disabled in Windows Startup apps)" :
        L"Start at sign-in (this Windows user)");
    SendMessageW(startup_check, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
}

void toggle_startup(HWND hwnd)
{
    const bool was = SendMessageW(startup_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    startup::Place at;
    const auto result = startup::real_place(at)
        ? startup::set(at, !was)
        : startup::Result{false, L"Could not find the Startup folder or this app's location."};
    const bool now = result.ok ? !was : was; // A failure restores the prior check.
    SendMessageW(startup_check, BM_SETCHECK, now ? BST_CHECKED : BST_UNCHECKED, 0);
    if (!result.ok)
        MessageBoxW(hwnd, (L"Start at sign-in was not changed. " + result.text).c_str(), title,
                    MB_ICONWARNING);
    else if (!result.text.empty())
        MessageBoxW(hwnd, result.text.c_str(), title, MB_ICONINFORMATION);
}

void refresh(HWND hwnd, DWORD action)
{
    const auto text = message();
    const auto buffer = buffer_message();
    SetWindowTextW(details, (buffer.empty() ? text : buffer + L"\r\n" + text).c_str());
    // The tip is truncated. During a trial, its state replaces the version.
    const auto tip = (buffer.empty() ? std::wstring(title) : L"FrameRelay - " + buffer) + L" - " + text;
    wcsncpy_s(icon.szTip, tip.c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(action, &icon) && action == NIM_ADD)
        settings(hwnd);
}

// One snapshot per open, never a capture session or a polling loop.
// The UI joins only after the worker has posted its completion message.
void inspect_devices(HWND hwnd)
{
    if (inspecting) return;
    inspecting = true;
    SetWindowTextW(monitor_text, L"Reading display mode...");
    SetWindowTextW(playback_text, L"Reading playback mix...");
    try {
        inspector = std::jthread([hwnd] {
            try { monitor_result = display_info(); }
            catch (...) { monitor_result = L"Display unavailable"; }
            try { playback_result = audio_info(); }
            catch (...) { playback_result = L"Audio unavailable"; }
            if (window.load() == hwnd) PostMessageW(hwnd, devices_ready, 0, 0);
        });
    } catch (...) {
        inspecting = false;
        SetWindowTextW(monitor_text, L"Display unavailable");
        SetWindowTextW(playback_text, L"Audio unavailable");
    }
}

void settings(HWND hwnd)
{
    if (IsWindowVisible(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
        inspect_devices(hwnd);
        return;
    }
    Settings saved;
    uint32_t seen = 0;
    {
        // Read the pair and the revision it belongs to together.
        std::lock_guard guard(rates_lock);
        saved = store.load();
        seen = revision;
    }
    SetWindowTextW(local_edit, saved.local.c_str());
    SetWindowTextW(peer_edit, saved.peer.c_str());
    SetWindowTextW(port_edit, std::to_wstring(saved.port).c_str());
    if (port_override) {
        const auto note = L"This run uses --port " + std::to_wstring(port_override) +
                          L". Restart without --port to use or edit the saved port.";
        SetWindowTextW(port_note, note.c_str());
    }
    show_rates(saved.mbps, saved.fps, saved.app_capture, seen);
    show_startup();
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd);
    SetFocus(local_edit);
    inspect_devices(hwnd);
}

void start(const Settings& pair, fr::Binding ready = {})
{
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
    {
        std::lock_guard guard(status_lock);
        current = L"Starting sender...";
    }
    if (HWND hwnd = window.load())
        PostMessageW(hwnd, update_status, 0, 0);
    listening = ready ? std::move(ready) : fr::listener_for({}, pair.address(pair.local));
    worker = std::jthread(sender, listening, pair.address(pair.peer));
}

void save(HWND hwnd)
{
    auto read = [](HWND field) {
        wchar_t value[64]{};
        const int length = GetWindowTextLengthW(field);
        if (length <= 0 || length >= 64 || GetWindowTextW(field, value, 64) != length)
            return std::wstring{};
        return std::wstring(value);
    };
    Settings pair{read(local_edit), read(peer_edit)};
    if (!pair.valid()) {
        MessageBoxW(hwnd, L"Enter two different private LAN IPv4 addresses.", title,
                    MB_ICONWARNING);
        return;
    }
    pair.port = fr::parse_port(read(port_edit));
    if (!pair.port) {
        MessageBoxW(hwnd, L"Enter a TCP port from 1024 to 49151 or 52110 for older versions. "
                          L"Windows may reserve 52110.", title, MB_ICONWARNING);
        return;
    }
    if (!pair.rates(read(mbps_edit), read(fps_edit))) {
        MessageBoxW(hwnd, L"Use whole numbers from 1 to 100000 Mbps and 1 to 240 FPS.",
                    title, MB_ICONWARNING);
        return;
    }
    pair.app_capture = capture_checked();
    // AC-125. Hold the exclusive socket across the save and the handoff.
    // A conflict or failed write discards only the candidate.
    int error = 0;
    Commit result = Commit::failed;
    auto ready = fr::reserve_and_save(listening, pair.address(pair.local), error, [&] {
        result = commit_local(pair, shown_revision);
        return result == Commit::saved;
    });
    if (error) {
        const auto reason = fr::listen_error(pair.effective_port(), error);
        const auto text = std::wstring(reason.begin(), reason.end()) +
                          L" Nothing was changed." +
                          (port_override ? L" Restart without --port to change the port." : L"");
        MessageBoxW(hwnd, text.c_str(), title, MB_ICONERROR);
        return;
    }
    switch (result) {
    case Commit::stale: {
        // The Mac changed the settings after this window was filled in. Keep
        // the user's entries; a second Save deliberately applies them.
        const auto now = current_rates();
        shown_mbps = std::to_wstring(now.mbps);
        shown_fps = std::to_wstring(now.fps);
        shown_capture = now.app_capture;
        shown_revision = now.revision;
        const auto text = L"The allowed Mac changed the settings to " + shown_mbps +
                          L" Mbps, " + shown_fps + L" FPS and app capture " +
                          (now.app_capture ? L"on" : L"off") +
                          L" while this window was open. Nothing was saved. "
                          L"Your entries were kept; choose Save and listen again to apply them.";
        MessageBoxW(hwnd, text.c_str(), title, MB_ICONWARNING);
        return;
    }
    case Commit::failed:
        MessageBoxW(hwnd, L"Could not save settings. The current pair is unchanged.",
                    title, MB_ICONERROR);
        return;
    case Commit::saved:
        break;
    }
    ShowWindow(hwnd, SW_HIDE);
    start(pair, std::move(ready)); // Joins the already invalidated worker without holding rates_lock.
}

// Refresh the open window after a remote change, unless the user has edited
// the rate fields or the capture option; then the revision check at Save
// reports the conflict.
void remote_rates_applied()
{
    if (!window.load() || !IsWindowVisible(window.load()))
        return; // The next open reloads the saved pair.
    if (field_text(mbps_edit) != shown_mbps || field_text(fps_edit) != shown_fps ||
        capture_checked() != shown_capture)
        return;
    const auto now = current_rates();
    show_rates(now.mbps, now.fps, now.app_capture, now.revision);
}

void menu(HWND hwnd)
{
    POINT pt{};
    GetCursorPos(&pt);
    HMENU popup = CreatePopupMenu();
    AppendMenuW(popup, MF_DISABLED | MF_STRING, 0, title);
    AppendMenuW(popup, MF_DISABLED | MF_STRING, 0, message().c_str());
    if (const auto buffer = buffer_message(); !buffer.empty())
        AppendMenuW(popup, MF_DISABLED | MF_STRING, 0, buffer.c_str());
    AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(popup, MF_STRING, edit_id, L"Settings and status...");
    AppendMenuW(popup, MF_STRING, quit_id, L"Exit");
    SetForegroundWindow(hwnd);
    TrackPopupMenu(popup, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(popup);
}

bool controls(HWND hwnd)
{
    auto add = [hwnd](LPCWSTR cls, LPCWSTR label, int x, int y, int w, int h,
                      int id = 0, DWORD flags = 0) {
        HWND child = CreateWindowExW(
            0, cls, label, WS_CHILD | WS_VISIBLE | flags, x, y, w, h, hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), 0);
        return child;
    };
    add(L"BUTTON", L"Primary display", 16, 10, 492, 81, 0, BS_GROUPBOX);
    monitor_text = add(L"STATIC", L"", 30, 31, 464, 54, 0, SS_NOPREFIX);
    add(L"BUTTON", L"Default playback device  /  Windows mix", 16, 96, 492, 81, 0, BS_GROUPBOX);
    playback_text = add(L"STATIC", L"", 30, 117, 464, 54, 0, SS_NOPREFIX);
    add(L"BUTTON", L"Transmission", 16, 182, 492, 85, 0, BS_GROUPBOX);
    details = add(L"STATIC", L"", 30, 203, 464, 58, 0, SS_NOPREFIX);
    add(L"STATIC", L"This Windows PC (IPv4)", 16, 282, 175, 20);
    add(L"STATIC", L"Allowed Mac (IPv4)", 207, 282, 175, 20);
    add(L"STATIC", L"Saved TCP port", 398, 282, 110, 20);
    local_edit = add(L"EDIT", L"", 16, 302, 175, 24, 201, WS_BORDER | WS_TABSTOP);
    peer_edit = add(L"EDIT", L"", 207, 302, 175, 24, 202, WS_BORDER | WS_TABSTOP);
    port_edit = add(L"EDIT", L"", 398, 302, 110, 24, 205,
                    WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL | (port_override ? ES_READONLY : 0));
    port_note = add(L"STATIC", L"Use the default 42110 or enter a port for this PC and the Mac.", 16, 334, 492, 33);
    auto port_warning = add(L"STATIC",
        L"Use 1024-49151 or legacy 52110. Windows may reserve 52110.\r\n"
        L"Match the port in OBS. Switching interrupts video and audio.", 16, 369, 492, 34);
    add(L"STATIC", L"Format selection (Mbps)", 16, 412, 236, 20);
    add(L"STATIC", L"Target FPS", 272, 412, 236, 20);
    mbps_edit = add(L"EDIT", L"", 16, 432, 236, 24, 203, WS_BORDER | WS_TABSTOP | ES_NUMBER);
    fps_edit = add(L"EDIT", L"", 272, 432, 236, 24, 204, WS_BORDER | WS_TABSTOP | ES_NUMBER);
    auto exceed = add(L"STATIC", L"Actual traffic can exceed this value.", 16, 460, 492, 18);
    add(L"STATIC", L"Trusted LAN only. Unencrypted screen and audio.\r\n"
                   L"Allowed Mac can view device names and change rates, capture and cursors.",
        16, 484, 492, 32);
    // AC-024. Saved with Save and listen, not applied on click.
    capture_check = add(L"BUTTON", L"Use app capture for fullscreen and borderless windows",
                        16, 520, 492, 20, capture_id, WS_TABSTOP | BS_AUTOCHECKBOX);
    if (capture_check)
        SendMessageW(capture_check, BM_SETCHECK, BST_CHECKED, 0);
    auto warning = add(L"STATIC",
                       L"When off, the full desktop is sent, including overlays and notifications.",
                       34, 540, 474, 18, 0, SS_NOPREFIX);
    startup_check = add(L"BUTTON", L"Start at sign-in (this Windows user)", 16, 564, 492, 20,
                        startup_id, WS_TABSTOP | BS_CHECKBOX);
    auto apply = add(L"BUTTON", L"Save and listen", 370, 590, 138, 30, save_id,
                     WS_TABSTOP | BS_DEFPUSHBUTTON);
    add(L"BUTTON", L"Exit", 16, 590, 82, 30, quit_id, WS_TABSTOP);
    return local_edit && peer_edit && port_edit && port_note && port_warning &&
           mbps_edit && fps_edit && details && apply &&
           monitor_text && playback_text && exceed && startup_check && capture_check && warning;
}

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (taskbar_created && msg == taskbar_created) {
        refresh(hwnd, NIM_ADD);
        return 0;
    }
    switch (msg) {
    case WM_CREATE:
        return controls(hwnd) ? 0 : -1;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case edit_id: settings(hwnd); break;
        case IDOK:
        case save_id: save(hwnd); break;
        case IDCANCEL: ShowWindow(hwnd, SW_HIDE); break;
        case quit_id: DestroyWindow(hwnd); break;
        case startup_id:
            if (HIWORD(wp) == BN_CLICKED)
                toggle_startup(hwnd);
            break;
        }
        return 0;
    case tray_event:
        if (lp == WM_RBUTTONUP)
            menu(hwnd);
        else if (lp == WM_LBUTTONUP)
            settings(hwnd);
        return 0;
    case devices_ready:
        if (inspecting && inspector.joinable()) {
            inspector.join();
            inspecting = false;
            SetWindowTextW(monitor_text, monitor_result.c_str());
            SetWindowTextW(playback_text, playback_result.c_str());
        }
        return 0;
    case update_status:
        refresh(hwnd, NIM_MODIFY);
        return 0;
    case rates_changed:
        remote_rates_applied();
        return 0;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        window.store(nullptr);
        {
            std::lock_guard guard(rates_lock);
            worker.request_stop();
        }
        Shell_NotifyIconW(NIM_DELETE, &icon);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

void status(std::string text)
{
    {
        std::lock_guard guard(status_lock);
        current.assign(text.begin(), text.end());
    }
    if (HWND hwnd = window.load())
        PostMessageW(hwnd, update_status, 0, 0);
}

void send_buffer_status(std::string text)
{
    {
        std::lock_guard guard(status_lock);
        buffer_state.assign(text.begin(), text.end());
    }
    if (HWND hwnd = window.load())
        PostMessageW(hwnd, update_status, 0, 0);
}

SenderRates current_rates()
{
    std::lock_guard guard(rates_lock);
    return {active.mbps, active.fps, revision, active.app_capture, active.cursors};
}

bool save_remote_rates(std::stop_token stop, SenderRates expected, uint32_t mbps, uint32_t fps,
                       bool app_capture, uint32_t cursors)
{
    {
        std::lock_guard guard(rates_lock);
        // A local save sets this under the same lock before restarting.
        if (stop.stop_requested())
            return false;
        if (expected.revision != revision || expected.mbps != active.mbps ||
            expected.fps != active.fps || expected.app_capture != active.app_capture ||
            expected.cursors != active.cursors || cursors > 3)
            return false;
        if (!mbps || mbps > 100000 || !fps || fps > 240 || !active.valid())
            return false;
        // The whole persisted record must still be the one this worker runs.
        // A legacy record reads with app capture on, the migrated default.
        if (!store.load().same(active))
            return false;
        const bool endpoints_changed = mbps != active.mbps || fps != active.fps ||
                                       app_capture != active.app_capture;
        const bool cursors_changed = cursors != active.cursors;
        if (!endpoints_changed && !cursors_changed)
            return true; // No-op: nothing written, revision unchanged.
        const Write fields = !cursors_changed ? Write::endpoints :
                             endpoints_changed ? Write::both : Write::cursors;
        auto next = active;
        next.mbps = mbps;
        next.fps = fps;
        next.app_capture = app_capture;
        next.cursors = cursors;
        if (!store.save(next, fields))
            return false; // Active settings and revision stay unchanged.
        active = std::move(next);
        ++revision;
    }
    if (HWND hwnd = window.load())
        PostMessageW(hwnd, rates_changed, 0, 0);
    return true;
}

namespace {
// AC-014/016/024/025/026 self-test with fake persistence and a fake server
// thread. Keep the exact old record text and model the separate DWORD.
std::wstring fake_text;
uint32_t fake_cursors = SenderRates::default_cursors;
Write fake_fields = Write::endpoints;
bool fake_fail = false;
std::atomic<int> fake_writes{0};
std::atomic<int> fake_exits{0};

bool fake_save(const Settings& pair, Write fields)
{
    fake_fields = fields;
    if (fake_fail)
        return false;
    if (fields != Write::cursors) fake_text = pair.encode();
    if (fields != Write::endpoints) fake_cursors = pair.cursors;
    ++fake_writes;
    return true;
}

Settings fake_load()
{
    auto saved = Settings::checked(fake_text);
    saved.cursors = fake_cursors;
    return saved;
}

// Keeps applying remote changes, of the rates and the capture option, until
// a local save invalidates it.
void fake_serve(std::stop_token stop, fr::Binding, sockaddr_in) noexcept
{
    for (;;) {
        const auto now = current_rates();
        const bool applied = save_remote_rates(stop, now, now.mbps == 100 ? 200 : 100, now.fps,
                                               !now.app_capture);
        if (!applied && stop.stop_requested())
            break;
        std::this_thread::yield();
    }
    ++fake_exits;
}

bool equal(SenderRates a, uint32_t mbps, uint32_t fps, uint32_t rev, bool app_capture)
{
    return a.mbps == mbps && a.fps == fps && a.revision == rev && a.app_capture == app_capture;
}

bool rates_self_test()
{
    const auto real_store = store;
    const auto real_sender = sender;
    store = {fake_save, fake_load};
    sender = fake_serve;

    Settings base;
    base.local = L"192.168.1.2";
    base.peer = L"192.168.1.3";
    const std::wstring legacy = L"192.168.1.2 192.168.1.3 8000 60";

    // AC-024. One record holds addresses, rates and the option, and fits the
    // registry read buffer even at its longest.
    Settings longest;
    longest.local = L"192.168.255.255";
    longest.peer = L"192.168.255.254";
    longest.mbps = 100000;
    longest.fps = 240;
    longest.app_capture = false;
    bool ok = base.app_capture && longest.encode().size() < 64 &&
              base.encode() == legacy + L" 1 42110" &&
              Settings::decode(longest.encode()).same(longest) &&
              Settings::decode(base.encode()).same(base);

    // AC-123. The old five-field format can also have a non-default mode.
    auto old = Settings::checked(L"192.168.1.2 192.168.1.3 600 24 0");
    ok = ok && old.valid() && old.mbps == 600 && old.fps == 24 &&
         !old.app_capture && old.port == fr::port;
    for (auto port : {1024, 49151, 52110}) {
        old.port = static_cast<uint16_t>(port);
        ok = ok && Settings::checked(old.encode()).same(old);
    }
    for (auto bad : {L"", L"0", L"1023", L"49152", L"42110 ", L"42110 1", L"-2000", L"65536"})
        ok = ok && !Settings::checked(legacy + L" 0 " + bad).valid();

    // AC-025. Legacy records migrate on read with app capture on.
    fake_text = L"192.168.1.2 192.168.1.3";
    ok = ok && fake_load().same(base) && fake_load().app_capture;
    fake_text = legacy;
    const auto migrated = fake_load();
    ok = ok && migrated.same(base) && migrated.app_capture;
    {
        std::lock_guard guard(rates_lock);
        active = migrated;
        revision = 1;
    }
    std::stop_source live;
    const auto token = live.get_token();
    const auto first = current_rates();
    ok = ok && equal(first, 8000, 60, 1, true);

    // No-op succeeds without writing or bumping the revision; a legacy
    // record is left as it is until something actually changes.
    ok = ok && save_remote_rates(token, first, 8000, 60, true) && fake_writes == 0 &&
         fake_text == legacy && equal(current_rates(), 8000, 60, 1, true);
    // AC-026. Conflicts: stale revision, stale rates, stale capture option.
    ok = ok && !save_remote_rates(token, {8000, 60, 0, true}, 500, 30, true);
    ok = ok && !save_remote_rates(token, {7000, 60, 1, true}, 500, 30, true);
    ok = ok && !save_remote_rates(token, {8000, 60, 1, false}, 8000, 60, false);
    ok = ok && !save_remote_rates(token, {8000, 60, 1, false}, 8000, 60, true);
    // Changed persisted record: address, option or an unreadable value.
    fake_text = L"192.168.1.2 192.168.1.4 8000 60 1";
    ok = ok && !save_remote_rates(token, first, 8000, 60, true);
    ok = ok && !save_remote_rates(token, first, 500, 30, true);
    fake_text = legacy + L" 0";
    ok = ok && !save_remote_rates(token, first, 8000, 60, true);
    ok = ok && !save_remote_rates(token, first, 8000, 60, false);
    fake_text = legacy + L" 1 52110";
    ok = ok && !save_remote_rates(token, first, 500, 30, true);
    fake_text = legacy + L" 2";
    ok = ok && !save_remote_rates(token, first, 8000, 60, false);
    fake_text = legacy;
    // Out-of-range values, with either option.
    ok = ok && !save_remote_rates(token, first, 0, 30, true) &&
         !save_remote_rates(token, first, 100001, 30, false) &&
         !save_remote_rates(token, first, 500, 241, true) &&
         !save_remote_rates(token, first, 0, 60, false);
    ok = ok && fake_writes == 0 && fake_text == legacy && equal(current_rates(), 8000, 60, 1, true);
    // Failed writes leave the active settings, the revision and the record
    // unchanged: rates only, option only, and both together.
    fake_fail = true;
    ok = ok && !save_remote_rates(token, first, 500, 30, true) &&
         !save_remote_rates(token, first, 8000, 60, false) &&
         !save_remote_rates(token, first, 500, 30, false) &&
         equal(current_rates(), 8000, 60, 1, true) && fake_text == legacy;
    fake_fail = false;
    ok = ok && fake_writes == 0;
    // Option-only change persists the full record and bumps the revision once.
    ok = ok && save_remote_rates(token, first, 8000, 60, false) &&
         equal(current_rates(), 8000, 60, 2, false) && fake_writes == 1 &&
         fake_text == legacy + L" 0 42110";
    // Replaying the old expectation is a conflict.
    ok = ok && !save_remote_rates(token, first, 8000, 60, false) &&
         !save_remote_rates(token, first, 500, 30, true);
    const auto second = current_rates();
    // No-op with the option off writes nothing.
    ok = ok && save_remote_rates(token, second, 8000, 60, false) && fake_writes == 1 &&
         equal(current_rates(), 8000, 60, 2, false);
    // A rate change keeps the option and the addresses.
    ok = ok && save_remote_rates(token, second, 500, 30, false) &&
         equal(current_rates(), 500, 30, 3, false) && fake_writes == 2 &&
         fake_text == L"192.168.1.2 192.168.1.3 500 30 0 42110";
    // Rates and option together: one write, one revision.
    ok = ok && save_remote_rates(token, current_rates(), 600, 24, true) &&
         equal(current_rates(), 600, 24, 4, true) && fake_writes == 3 &&
         fake_text == L"192.168.1.2 192.168.1.3 600 24 1 42110";
    // A stopped worker can no longer apply anything.
    live.request_stop();
    ok = ok && !save_remote_rates(token, current_rates(), 700, 30, true) &&
         !save_remote_rates(token, current_rates(), 600, 24, false) && fake_writes == 3;
    // Local edits based on an old revision are rejected; failures keep state.
    auto off = base;
    off.mbps = 600;
    off.fps = 24;
    off.app_capture = false;
    ok = ok && commit_local(base, 1) == Commit::stale && commit_local(off, 3) == Commit::stale;
    fake_fail = true;
    ok = ok && commit_local(base, 4) == Commit::failed && commit_local(off, 4) == Commit::failed &&
         equal(current_rates(), 600, 24, 4, true) &&
         fake_text == L"192.168.1.2 192.168.1.3 600 24 1 42110";
    fake_fail = false;
    // Local option-only save persists the option and bumps the revision.
    ok = ok && commit_local(off, 4) == Commit::saved && equal(current_rates(), 600, 24, 5, false) &&
         fake_text == L"192.168.1.2 192.168.1.3 600 24 0 42110" && fake_writes == 4;
    // Saving the same record again does not bump the revision.
    ok = ok && commit_local(off, 5) == Commit::saved && equal(current_rates(), 600, 24, 5, false);

    // Restart: a busy worker must be invalidated atomically and joined
    // without deadlock, then the new worker must stop cleanly.
    if (ok) {
        Settings running;
        {
            std::lock_guard guard(rates_lock);
            running = active;
        }
        const int before = fake_writes;
        start(running);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (fake_writes < before + 5 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ok = fake_writes >= before + 5;
        Commit result = Commit::stale;
        for (int tries = 0; ok && result == Commit::stale && tries < 100000; ++tries)
            result = commit_local(base, current_rates().revision);
        ok = ok && result == Commit::saved;
        {
            // The invalidated worker cannot overwrite the local save,
            // including the capture option it keeps toggling.
            std::lock_guard guard(rates_lock);
            ok = ok && fake_load().same(base) && active.same(base) && active.app_capture;
        }
        start(base);
        ok = ok && fake_exits == 1;
        {
            std::lock_guard guard(rates_lock);
            worker.request_stop();
        }
        if (worker.joinable())
            worker.join();
        ok = ok && fake_exits == 2;
    }

    // AC-126. A temporary override affects only the address used to bind.
    // Local and remote writes preserve the saved port across the next launch.
    listening.reset();
    port_override = 52110;
    auto custom_port = base;
    custom_port.port = 32001;
    std::stop_source session;
    ok = ok && commit_local(custom_port, current_rates().revision) == Commit::saved &&
         fake_load().port == 32001 && ntohs(active.address(active.local).sin_port) == 52110 &&
         save_remote_rates(session.get_token(), current_rates(), 900, 30, false) &&
         fake_load().port == 32001 && active.port == 32001 && active.effective_port() == 52110;
    // AC-131/134/135. Both values are guarded by one revision. A cursor
    // edit must not leak the command-line port into the Build 36 record.
    const auto before_cursor = current_rates();
    const auto endpoint_text = fake_text;
    const auto request = session.get_token();
    const int previous_writes = fake_writes;
    auto wrong = before_cursor;
    wrong.cursors = 2;
    ok = ok && before_cursor.cursors == 1 &&
         !save_remote_rates(request, wrong, 900, 30, false, 0) &&
         !save_remote_rates(request, before_cursor, 900, 30, false, 4);
    fake_cursors = 0;
    ok = ok && !save_remote_rates(request, before_cursor, 900, 30, false, 2) &&
         commit_local(custom_port, before_cursor.revision) == Commit::failed;
    fake_cursors = 1;
    fake_fail = true;
    ok = ok && !save_remote_rates(request, before_cursor, 900, 30, false, 2) &&
         fake_fields == Write::cursors &&
         !save_remote_rates(request, before_cursor, 700, 60, true, 2) &&
         fake_fields == Write::both && fake_text == endpoint_text && fake_cursors == 1 &&
         fake_writes == previous_writes && fake_load().same(active) &&
         current_rates().revision == before_cursor.revision;
    fake_fail = false;
    for (uint32_t mask : {0u, 2u, 3u}) {
        const auto now = current_rates();
        const int writes = fake_writes;
        ok = ok && save_remote_rates(request, now, 900, 30, false, mask) &&
             fake_fields == Write::cursors && fake_text == endpoint_text &&
             fake_load().same(active) && fake_load().cursors == mask &&
             current_rates().revision == now.revision + 1 &&
             !save_remote_rates(request, now, 900, 30, false, 1) &&
             save_remote_rates(request, current_rates(), 900, 30, false, mask) &&
             fake_writes == writes + 1;
    }
    // An older receiver and the local form cannot change cursor choices.
    ok = ok && save_remote_rates(request, current_rates(), 600, 60, true) &&
         fake_fields == Write::endpoints && fake_load().cursors == 3 &&
         commit_local(custom_port, current_rates().revision) == Commit::saved &&
         fake_fields == Write::endpoints && current_rates().cursors == 3 &&
         save_remote_rates(request, current_rates(), 750, 30, false, 2) &&
         fake_fields == Write::both && active.cursors == 2 && fake_load().same(active) &&
         active.effective_port() == 52110 &&
         fake_text == L"192.168.1.2 192.168.1.3 750 30 0 32001";
    // Build 36 decodes exactly the same Endpoints even without Cursors.
    const auto downgrade = Settings::checked(fake_text);
    port_override = 0;
    ok = ok && downgrade.valid() && downgrade.effective_port() == 32001 &&
         downgrade.fps == 30 && !downgrade.app_capture && downgrade.cursors == 1 &&
         fake_load().cursors == 2 && fake_load().effective_port() == 32001;

    store = real_store;
    sender = real_sender;
    {
        std::lock_guard guard(rates_lock);
        active = {};
        revision = 0;
    }
    {
        std::lock_guard guard(status_lock);
        current = L"Configure both endpoints to enable capture.";
    }
    return ok;
}

// AC-019 self-test. Uses real .lnk files, but only under a fresh directory in
// %TEMP%; the real Startup folder and HKCU are never read or written.
bool fake_startup_off = false;
bool fake_startup_disabled() { return fake_startup_off; }

bool touch(const std::wstring& path)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(file);
    return true;
}

int file_count(const std::wstring& dir)
{
    int count = 0;
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE)
        return -1;
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            ++count;
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return count;
}

// Removes only what the test created under its own root.
void remove_tree(const std::wstring& dir)
{
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = found.cFileName;
            if (name == L"." || name == L"..")
                continue;
            const auto path = dir + L"\\" + name;
            if (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(path.c_str())
                                                                    : DeleteFileW(path.c_str());
            else if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(path);
            else
                DeleteFileW(path.c_str());
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    RemoveDirectoryW(dir.c_str());
}

bool startup_self_test()
{
    using startup::Own;
    wchar_t temp[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(MAX_PATH + 1, temp);
    if (!length || length > MAX_PATH)
        return false;
    const auto root = startup::long_path(temp) + L"FrameRelay-AC019-" +
                      std::to_wstring(GetCurrentProcessId()) + L"-" +
                      std::to_wstring(GetTickCount64());
    if (!CreateDirectoryW(root.c_str(), nullptr))
        return false;
    const auto folder = root + L"\\Startup";
    const auto moved = root + L"\\Moved";
    startup::Place at{folder, root + L"\\App\\FrameRelay.exe", fake_startup_disabled};
    const auto ours = folder + L"\\" + startup::link_name;
    bool ok = CreateDirectoryW(folder.c_str(), nullptr) &&
              CreateDirectoryW((root + L"\\App").c_str(), nullptr) &&
              CreateDirectoryW(moved.c_str(), nullptr) && touch(at.exe);
    {
        startup::Com com;
        // Default off; enabling creates one owned link; repeating adds nothing.
        ok = ok && startup::scan(at).own == Own::none && !startup::scan(at).on();
        ok = ok && startup::set(at, true).ok && startup::scan(at).on() && file_count(folder) == 1;
        ok = ok && startup::set(at, true).ok && file_count(folder) == 1;
        const auto made = startup::read_link(ours);
        ok = ok && made.ok && made.description == startup::marker &&
             startup::same_file(made.target, at.exe);
        ok = ok && startup::set(at, false).ok && !startup::exists(ours);

        // Same name, not ours: never overwritten or deleted.
        ok = ok && SUCCEEDED(startup::save_link(ours, at.exe, L"By hand", L"", false)) &&
             startup::scan(at).own == Own::foreign && startup::scan(at).manual;
        ok = ok && !startup::set(at, true).ok && startup::read_link(ours).description == L"By hand";
        ok = ok && startup::set(at, false).ok && startup::exists(ours) && DeleteFileW(ours.c_str());

        // Manual startup items prevent a second registration.
        const auto manual_link = folder + L"\\My FrameRelay.lnk";
        const auto manual_exe = folder + L"\\FrameRelay.exe";
        ok = ok && SUCCEEDED(startup::save_link(manual_link, at.exe, L"Mine", L"--mine", false)) &&
             touch(manual_exe);
        auto result = startup::set(at, true);
        ok = ok && !result.ok && !result.text.empty() && file_count(folder) == 2;
        result = startup::set(at, false);
        ok = ok && result.ok && !result.text.empty() && !startup::exists(ours) &&
             startup::exists(manual_exe) && startup::read_link(manual_link).args == L"--mine";
        ok = ok && DeleteFileW(manual_link.c_str()) && DeleteFileW(manual_exe.c_str());

        // An owned link changed outside the app is never deleted.
        ok = ok && startup::set(at, true).ok &&
             SUCCEEDED(startup::save_link(ours, at.exe, nullptr, L"--changed", true)) &&
             startup::scan(at).own == Own::changed;
        ok = ok && !startup::set(at, false).ok && startup::read_link(ours).args == L"--changed";
        ok = ok && DeleteFileW(ours.c_str());

        // Moved EXE: the owned link follows the new location.
        ok = ok && startup::set(at, true).ok;
        const auto new_exe = moved + L"\\FrameRelay.exe";
        ok = ok && MoveFileW(at.exe.c_str(), new_exe.c_str());
        at.exe = new_exe;
        ok = ok && startup::scan(at).own == Own::moved && !startup::scan(at).on();
        ok = ok && startup::set(at, true).ok && startup::scan(at).own == Own::ours &&
             startup::same_file(startup::read_link(ours).target, new_exe);
        ok = ok && startup::set(at, false).ok && !startup::exists(ours);

        // A stale OS disable record must not block registration. The OS
        // retains the disable and the user can find the link in Settings.
        fake_startup_off = true;
        result = startup::set(at, true);
        ok = ok && result.ok && !result.text.empty() && startup::scan(at).on() &&
             startup::scan(at).disabled && startup::set(at, false).ok && !startup::exists(ours);
        fake_startup_off = false;

        // Failure: a missing Startup folder reports an error and creates nothing.
        auto missing = at;
        missing.folder = root + L"\\Missing";
        result = startup::set(missing, true);
        ok = ok && !result.ok && !result.text.empty() && !startup::exists(missing.folder);
    }
    remove_tree(root);
    return ok && !startup::exists(root);
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int)
{
    if (args && std::wcsstr(args, L"--compression-test"))
        return compression_main(args);
    const auto options = fr::trial::parse(args);
    if (options.invalid) {
        if (std::wcsstr(args, L"--wgc-early-followup") && std::wcsstr(args, L"--early-window-trace"))
            MessageBoxW(nullptr, L"--wgc-early-followup and --early-window-trace cannot be used together, in any order. "
                                 L"A second early submission would cut the traced window short. "
                                 L"Remove one of them. Nothing was started.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--port"))
            MessageBoxW(nullptr, L"Invalid command. Use --port once, with a decimal number from 1024 "
                                 L"to 49151 or legacy 52110, which Windows may reserve. "
                                 L"Keep the usual diagnostic option order. Nothing was started.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--early-window-trace"))
            MessageBoxW(nullptr, L"Invalid early window trace command. Nothing was started.\r\n\r\n"
                                 L"Use --profile --send-buffer-mib 256 --retry-readback-pair-4ms --wgc-early-submit "
                                 L"--early-window-trace --gpu-trace fence --frame-trace. "
                                 L"The send buffer option is optional and also accepts 32 or 128. One WGC setting can "
                                 L"directly follow --profile. The retry option and --wgc-early-submit stay together "
                                 L"and can also come first or before the send buffer option. "
                                 L"Keep the three trace options last, in this order. --port N can come first or last. "
                                 L"Other retries, probes, --wgc-trace and --gpu-trace baseline are incompatible.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--wgc-early-followup"))
            MessageBoxW(nullptr, L"Invalid early follow-up command. Nothing was started.\r\n\r\n"
                                 L"Use --retry-readback-pair-4ms --wgc-early-submit --wgc-early-followup once, "
                                 L"together and in this order, alone or with a live profile. "
                                 L"With --profile, --gpu-trace baseline or fence can follow, directly before a final --frame-trace. "
                                 L"Other retries, probes, --wgc-trace and --early-window-trace are incompatible.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--wgc-early-submit"))
            MessageBoxW(nullptr, L"Invalid early submit command. Nothing was started.\r\n\r\n"
                                 L"Use --wgc-early-submit once, directly after --retry-readback-pair-4ms, "
                                 L"alone or with a live profile. "
                                 L"With --profile, --gpu-trace baseline or fence can follow, directly before a final --frame-trace. "
                                 L"Other retries, probes and --wgc-trace are incompatible.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--retry-readback-pair-4ms"))
            MessageBoxW(nullptr, L"Invalid paired 4 ms retry command. Nothing was started.\r\n\r\n"
                                 L"Use --retry-readback-pair-4ms alone or with a live profile. "
                                 L"With --profile, --gpu-trace baseline or fence can follow, directly before a final --frame-trace. "
                                 L"Other retries, probes and --wgc-trace are incompatible.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--retry-readback-delayed-4ms"))
            MessageBoxW(nullptr, L"Invalid 4 ms retry command. Nothing was started.\r\n\r\n"
                                 L"Use --retry-readback-delayed-4ms alone or with a live profile. "
                                 L"With --profile, --gpu-trace baseline or fence can follow, directly before a final --frame-trace. "
                                 L"Other retries, probes and --wgc-trace are incompatible.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--wgc-trace"))
            MessageBoxW(nullptr, L"Invalid WGC trace option. Nothing was started.\r\n\r\n"
                                 L"Use --profile [other live options] --wgc-trace --gpu-trace baseline --frame-trace. "
                                 L"Keep these three trace options last, in this order. Probes are incompatible.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--gpu-trace"))
            MessageBoxW(nullptr, L"Invalid GPU trace option. Nothing was started.\r\n\r\n"
                                 L"Use --profile [other options] --gpu-trace baseline --frame-trace, or fence "
                                 L"instead of baseline. Both must be last, in this order, and not with a probe.",
                        title, MB_ICONERROR);
        else if (std::wcsstr(args, L"--send-buffer"))
            MessageBoxW(nullptr, L"Invalid send buffer option. Nothing was started.\r\n\r\n"
                                 L"Use --profile [one trial option] --send-buffer-mib 32, 128 or 256, "
                                 L"with the send buffer option last. Only one of --retry-readback "
                                 L"and --retry-readback-delayed (not with a probe) and then --frame-trace can follow it.", title, MB_ICONERROR);
        return ERROR_INVALID_PARAMETER;
    }
    port_override = options.portOverride;
    fr::trial::requested = options.mode;
    fr::trial::probe = options.probe;
    fr::trial::gpu_trace = options.gpuTrace;
    fr::readback::paired = options.retryReadbackPair4ms;
    fr::readback::four_ms = options.retryReadbackDelayed4ms || fr::readback::paired;
    fr::readback::delayed = options.retryReadbackDelayed || fr::readback::four_ms;
    fr::readback::requested = options.retryReadback || fr::readback::delayed;
    fr::early::requested = options.wgcEarlySubmit && fr::readback::paired;
    fr::early::followup = options.wgcEarlyFollowup && fr::early::requested;
    if (std::wcscmp(args, L"--self-test") == 0) {
        // AC-006. Exercise the settings decoder without touching HKCU.
        const auto legacy = Settings::decode(L"local peer");
        const auto custom = Settings::decode(L"local peer 100000 240");
        if (legacy.local != L"local" || legacy.peer != L"peer" ||
            legacy.mbps != 8000 || legacy.fps != 60 ||
            custom.mbps != 100000 || custom.fps != 240 ||
            Settings::decode(L"local peer 1 1").mbps != 1 ||
            !Settings::decode(L"local peer 100001 60").local.empty() ||
            !Settings::decode(L"local peer 8000 241").local.empty() ||
            !Settings::decode(L"local peer 0 60").local.empty() ||
            !Settings::decode(L"local peer 8000").local.empty() ||
            !Settings::decode(L"local peer 8000 60fps").local.empty() ||
            // AC-025. Records without the option read as app capture on.
            !legacy.app_capture || !custom.app_capture ||
            !Settings::decode(L"local peer 8000 60 1").app_capture ||
            Settings::decode(L"local peer 8000 60 0").app_capture ||
            Settings::decode(L"local peer 8000 60 0").local != L"local" ||
            Settings::decode(L"local peer 8000 60 0").fps != 60 ||
            !Settings::decode(L"local peer 8000 60 2").local.empty() ||
            !Settings::decode(L"local peer 8000 60 01").local.empty() ||
            !Settings::decode(L"local peer 8000 60 ").local.empty() ||
            !Settings::decode(L"local peer 8000 60 1 1").local.empty() ||
            !Settings::decode(L"local peer 8000 60 true").local.empty())
            return 2;
        try { check_device_labels(); }
        catch (...) { return 3; }
        WSADATA data{}; // Settings::valid() parses with InetPtonW.
        if (WSAStartup(MAKEWORD(2,2), &data))
            return 4;
        const bool rates_ok = rates_self_test();
        WSACleanup();
        if (!rates_ok)
            return 4;
        if (!startup_self_test())
            return 5;
        if (!fr::perf::writer_self_test()) return 6;
        return self_test();
    }

    HANDLE singleton = CreateMutexW(nullptr, FALSE, L"Local\\FrameRelay.Sender");
    if (!singleton || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (singleton)
            CloseHandle(singleton);
        return 0;
    }

    WSADATA data{};
    if (WSAStartup(MAKEWORD(2,2), &data))
        return 1;
    if (options.earlyWindowTrace) {
        // AC-137. Refuse saved settings that rule out live app capture at 60
        // FPS. A later change only leaves the trace without further rows.
        const auto now = store.load();
        if (now.valid() && (now.fps != 60 || !now.app_capture)) {
            MessageBoxW(nullptr, L"--early-window-trace needs a saved Target FPS of 60 and app capture turned on. "
                                 L"Nothing was started. Start once without the option, change the settings and try again.",
                        title, MB_ICONERROR);
            WSACleanup();
            CloseHandle(singleton);
            return ERROR_INVALID_PARAMETER;
        }
    }
    taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    // Keep both sizes alive for the window and any TaskbarCreated re-registration.
    const auto large_icon = fr::load_app_icon(instance, SM_CXICON, SM_CYICON);
    const auto small_icon = fr::load_app_icon(instance, SM_CXSMICON, SM_CYSMICON);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.hInstance = instance;
    wc.lpfnWndProc = proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = large_icon ? large_icon.get() : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = small_icon ? small_icon.get() : wc.hIcon;
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"FrameRelay.Sender";
    if (!RegisterClassExW(&wc))
        return 1;
    constexpr DWORD style = WS_OVERLAPPED | WS_SYSMENU | WS_CAPTION;
    RECT box{0, 0, 524, 636};
    AdjustWindowRect(&box, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title, style, CW_USEDEFAULT,
                                CW_USEDEFAULT, box.right-box.left, box.bottom-box.top,
                                nullptr, nullptr, instance, nullptr);
    if (!hwnd) {
        UnregisterClassW(wc.lpszClassName, instance);
        return 1;
    }
    window.store(hwnd);
    icon.cbSize = sizeof icon;
    icon.hWnd = hwnd;
    icon.uID = 1;
    icon.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    icon.uCallbackMessage = tray_event;
    icon.hIcon = wc.hIconSm;
    fr::send_buffer::trial.request(options.sendBufferMib);
    if (options.sendBufferMib) send_buffer_status(fr::send_buffer::trial.text());
    refresh(hwnd, NIM_ADD);

    if (options.profile) fr::perf::start_writer(options.frameTrace,
                                                 options.gpuTrace != fr::trial::GpuTrace::off, options.wgcTrace,
                                                 options.earlyWindowTrace);
    const auto saved = store.load();
    if (saved.valid()) {
        {
            std::lock_guard guard(rates_lock);
            active = saved;
            revision = 1;
        }
        start(saved);
    } else
        settings(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(hwnd, &msg))
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
    listening.reset();
    if (inspector.joinable()) inspector.join();
    UnregisterClassW(wc.lpszClassName, instance);
    fr::perf::stop_writer();
    WSACleanup();
    CloseHandle(singleton);
    return 0;
}
