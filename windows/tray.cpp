#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>

#include "../common/wire.hpp"

#include <atomic>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>

void serve(std::stop_token, std::string local, std::string peer) noexcept;
int self_test();

namespace {
constexpr wchar_t title[] = L"FrameRelay";
constexpr wchar_t registry[] = L"Software\\FrameRelay";
constexpr UINT tray_event = WM_APP + 1;
constexpr UINT update_status = WM_APP + 2;
constexpr int save_id = 101;
constexpr int edit_id = 102;
constexpr int quit_id = 103;

std::atomic<HWND> window;
std::mutex status_lock;
std::wstring current = L"Configure both endpoints to enable capture.";
std::jthread worker;
HWND local_edit, peer_edit, details;
UINT taskbar_created;
NOTIFYICONDATAW icon{};

std::wstring message()
{
    std::lock_guard guard(status_lock);
    return current;
}

struct Addresses {
    std::wstring local, peer;

    bool valid() const
    {
        IN_ADDR a{}, b{};
        return InetPtonW(AF_INET, local.c_str(), &a) == 1 &&
               InetPtonW(AF_INET, peer.c_str(), &b) == 1 &&
               fr::private_ip(ntohl(a.s_addr)) && fr::private_ip(ntohl(b.s_addr)) &&
               a.s_addr != b.s_addr && ntohl(a.s_addr) != INADDR_LOOPBACK &&
               ntohl(b.s_addr) != INADDR_LOOPBACK;
    }

    bool save() const
    {
        const auto joined = local + L" " + peer;
        // A single value prevents a partial update from mixing two pairs.
        HKEY key{};
        if (RegCreateKeyExW(HKEY_CURRENT_USER, registry, 0, nullptr, 0, KEY_SET_VALUE,
                            nullptr, &key, nullptr) != ERROR_SUCCESS)
            return false;
        const auto result = RegSetValueExW(
            key, L"Endpoints", 0, REG_SZ, reinterpret_cast<const BYTE*>(joined.c_str()),
            static_cast<DWORD>((joined.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
        return result == ERROR_SUCCESS;
    }

    static Addresses load()
    {
        wchar_t buffer[32]{};
        DWORD bytes = sizeof buffer;
        if (RegGetValueW(HKEY_CURRENT_USER, registry, L"Endpoints", RRF_RT_REG_SZ,
                         nullptr, buffer, &bytes) != ERROR_SUCCESS)
            return {};
        std::wstring pair(buffer);
        const auto pos = pair.find(L' ');
        if (pos == std::wstring::npos)
            return {};
        Addresses saved{pair.substr(0, pos), pair.substr(pos + 1)};
        return saved.valid() ? saved : Addresses{};
    }
};

void refresh(HWND hwnd, DWORD action)
{
    const auto text = message();
    SetWindowTextW(details, text.c_str());
    const auto tip = std::wstring(title) + L" - " + text;
    wcsncpy_s(icon.szTip, tip.c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(action, &icon) && action == NIM_ADD)
        ShowWindow(hwnd, SW_SHOW);
}

void settings(HWND hwnd)
{
    const auto saved = Addresses::load();
    SetWindowTextW(local_edit, saved.local.c_str());
    SetWindowTextW(peer_edit, saved.peer.c_str());
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd);
    SetFocus(local_edit);
}

void start(const Addresses& pair)
{
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
    {
        std::lock_guard guard(status_lock);
        current = L"Starting sender...";
    }
    PostMessageW(window.load(), update_status, 0, 0);
    // InetPtonW has already restricted these strings to IPv4 literals.
    const auto ascii = [](const std::wstring& ip) {
        std::string out;
        for (wchar_t c : ip)
            out.push_back(static_cast<char>(c));
        return out;
    };
    worker = std::jthread(serve, ascii(pair.local), ascii(pair.peer));
}

void save(HWND hwnd)
{
    wchar_t a[16]{}, b[16]{};
    GetWindowTextW(local_edit, a, 16);
    GetWindowTextW(peer_edit, b, 16);
    Addresses pair{a, b};
    if (!pair.valid()) {
        MessageBoxW(hwnd, L"Enter two different private LAN IPv4 addresses.", title,
                    MB_ICONWARNING);
        return;
    }
    if (!pair.save()) {
        MessageBoxW(hwnd, L"Could not save settings. The current pair is unchanged.",
                    title, MB_ICONERROR);
        return;
    }
    ShowWindow(hwnd, SW_HIDE);
    start(pair);
}

void menu(HWND hwnd)
{
    POINT pt{};
    GetCursorPos(&pt);
    HMENU popup = CreatePopupMenu();
    AppendMenuW(popup, MF_DISABLED | MF_STRING, 0, message().c_str());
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
    add(L"STATIC", L"Use only a trusted LAN. Screen and playback audio are sent unencrypted.",
        16, 14, 392, 32);
    add(L"STATIC", L"This Windows PC (IPv4)", 16, 54, 174, 20);
    add(L"STATIC", L"Allowed Mac (IPv4)", 16, 108, 174, 20);
    local_edit = add(L"EDIT", L"", 16, 74, 386, 24, 201, WS_BORDER | WS_TABSTOP);
    peer_edit = add(L"EDIT", L"", 16, 128, 386, 24, 202, WS_BORDER | WS_TABSTOP);
    SendMessageW(local_edit, EM_SETLIMITTEXT, 15, 0);
    SendMessageW(peer_edit, EM_SETLIMITTEXT, 15, 0);
    details = add(L"STATIC", L"", 16, 165, 386, 75, 0, SS_NOPREFIX);
    auto apply = add(L"BUTTON", L"Save and listen", 264, 246, 138, 30, save_id,
                     WS_TABSTOP | BS_DEFPUSHBUTTON);
    add(L"BUTTON", L"Exit", 16, 246, 82, 30, quit_id, WS_TABSTOP);
    return local_edit && peer_edit && details && apply;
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
        }
        return 0;
    case tray_event:
        if (lp == WM_RBUTTONUP)
            menu(hwnd);
        else if (lp == WM_LBUTTONUP)
            settings(hwnd);
        return 0;
    case update_status:
        refresh(hwnd, NIM_MODIFY);
        return 0;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        window.store(nullptr);
        worker.request_stop();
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

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int)
{
    if (std::wcscmp(args, L"--self-test") == 0)
        return self_test();

    HANDLE singleton = CreateMutexW(nullptr, FALSE, L"Local\\FrameRelay.Sender");
    if (!singleton || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (singleton)
            CloseHandle(singleton);
        return 0;
    }

    WSADATA data{};
    if (WSAStartup(MAKEWORD(2,2), &data))
        return 1;
    taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpfnWndProc = proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"FrameRelay.Sender";
    if (!RegisterClassW(&wc))
        return 1;
    constexpr DWORD style = WS_OVERLAPPED | WS_SYSMENU | WS_CAPTION;
    RECT box{0, 0, 420, 294};
    AdjustWindowRect(&box, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title, style, CW_USEDEFAULT,
                                CW_USEDEFAULT, box.right-box.left, box.bottom-box.top,
                                nullptr, nullptr, instance, nullptr);
    if (!hwnd)
        return 1;
    window.store(hwnd);
    icon.cbSize = sizeof icon;
    icon.hWnd = hwnd;
    icon.uID = 1;
    icon.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    icon.uCallbackMessage = tray_event;
    icon.hIcon = wc.hIcon;
    refresh(hwnd, NIM_ADD);

    const auto saved = Addresses::load();
    if (saved.valid())
        start(saved);
    else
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
    WSACleanup();
    CloseHandle(singleton);
    return 0;
}
