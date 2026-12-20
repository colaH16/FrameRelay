#pragma once

// AC-019. Current-user "Start at sign-in" through one app-owned shortcut in
// the user's Startup folder. The shortcut is ours only when its description
// is the marker below. Rules:
//  - never overwrite or delete a file this app did not create;
//  - never delete our shortcut once it was changed outside the app;
//  - leave manual startup items (EXE copies, other links) untouched; the
//    existing single-instance mutex stops a second copy from running;
//  - never re-enable an item turned off in Windows Startup apps settings;
//  - if the EXE moved, re-checking points our unchanged shortcut at the new location.
#include <windows.h>
#include <shlobj.h>

#include <string>

namespace startup {

constexpr wchar_t link_name[] = L"FrameRelay.lnk";
constexpr wchar_t marker[] = L"FrameRelay start at sign-in (created by FrameRelay)";

struct Place {
    std::wstring folder;  // Startup folder
    std::wstring exe;     // running EXE
    bool (*disabled)();   // turned off in Windows Startup apps settings?
};

enum class Own { none, ours, moved, changed, foreign };

struct Scan {
    Own own = Own::none;
    bool manual = false;   // another item that starts this EXE
    bool disabled = false;
    // Registration only. Windows controls whether it runs.
    bool on() const { return own == Own::ours; }
};

struct Result {
    bool ok;
    std::wstring text;  // error when !ok, otherwise an optional note
};

// Per-call COM scope; balanced even when COM is already initialized.
class Com {
    bool owned;
public:
    Com() : owned(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {}
    ~Com() { if (owned) CoUninitialize(); }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
};

inline bool exists(const std::wstring& path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool same_name(const std::wstring& a, const std::wstring& b)
{
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

inline std::wstring long_path(const std::wstring& path)
{
    const DWORD size = GetLongPathNameW(path.c_str(), nullptr, 0);
    if (!size)
        return path;
    std::wstring out(size, L'\0');
    const DWORD length = GetLongPathNameW(path.c_str(), out.data(), size);
    if (!length || length >= size)
        return path;
    out.resize(length);
    return out;
}

inline bool same_file(const std::wstring& a, const std::wstring& b)
{
    return same_name(long_path(a), long_path(b));
}

inline std::wstring leaf(const std::wstring& path)
{
    const auto slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

inline bool is_link(const std::wstring& name)
{
    return name.size() > 4 && same_name(name.substr(name.size() - 4), L".lnk");
}

struct Link {
    bool ok = false;
    std::wstring target, args, description;
};

// Reads a shortcut without resolving it, so nothing on disk changes.
inline Link read_link(const std::wstring& path)
{
    Link out;
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&link))))
        return out;
    IPersistFile* file = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
        wchar_t target[MAX_PATH]{}, args[1024]{}, description[1024]{};
        if (SUCCEEDED(file->Load(path.c_str(), STGM_READ)) &&
            SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) &&
            SUCCEEDED(link->GetArguments(args, 1024)) &&
            SUCCEEDED(link->GetDescription(description, 1024)))
            out = {true, target, args, description};
        file->Release();
    }
    link->Release();
    return out;
}

// Writes `path` to start `exe`. With `update`, the existing shortcut is
// loaded first and a null description or arguments keeps its current value.
inline HRESULT save_link(const std::wstring& path, const std::wstring& exe,
                         const wchar_t* description, const wchar_t* args, bool update)
{
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&link));
    if (FAILED(hr))
        return hr;
    IPersistFile* file = nullptr;
    hr = link->QueryInterface(IID_PPV_ARGS(&file));
    if (SUCCEEDED(hr) && update)
        hr = file->Load(path.c_str(), STGM_READWRITE);
    const auto slash = exe.find_last_of(L"\\/");
    const auto dir = slash == std::wstring::npos ? std::wstring{} : exe.substr(0, slash);
    if (SUCCEEDED(hr))
        hr = link->SetPath(exe.c_str());
    if (SUCCEEDED(hr))
        hr = link->SetWorkingDirectory(dir.c_str());
    if (SUCCEEDED(hr) && description)
        hr = link->SetDescription(description);
    if (SUCCEEDED(hr) && args)
        hr = link->SetArguments(args);
    if (SUCCEEDED(hr))
        hr = file->Save(path.c_str(), TRUE);
    if (file)
        file->Release();
    link->Release();
    return hr;
}

inline Scan scan(const Place& at, bool check_manual = true)
{
    Com com;
    Scan result;
    result.disabled = at.disabled && at.disabled();
    const auto ours = at.folder + L"\\" + link_name;
    if (exists(ours)) {
        const auto link = read_link(ours);
        if (!link.ok || link.description != marker || link.target.empty() ||
            (GetFileAttributesW(ours.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
            result.own = Own::foreign;
        else if (!link.args.empty())
            result.own = Own::changed;
        else if (same_file(link.target, at.exe))
            result.own = Own::ours;
        else if (!exists(link.target) && (GetLastError() == ERROR_FILE_NOT_FOUND ||
                                         GetLastError() == ERROR_PATH_NOT_FOUND))
            result.own = Own::moved;
        else
            result.own = Own::changed; // Points at another existing file.
    }
    if (!check_manual) return result;
    const auto exe_name = leaf(at.exe);
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((at.folder + L"\\*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE)
        return result;
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        const std::wstring name = found.cFileName;
        if (same_name(name, link_name) && result.own != Own::foreign)
            continue;
        if (same_name(name, exe_name))
            result.manual = true;
        else if (is_link(name)) {
            const auto link = read_link(at.folder + L"\\" + name);
            result.manual = link.ok && same_name(leaf(link.target), exe_name);
        }
    } while (!result.manual && FindNextFileW(search, &found));
    FindClose(search);
    return result;
}

inline std::wstring code(DWORD error)
{
    return L" (error " + std::to_wstring(error) + L").";
}

// Applies the choice now. On failure nothing that existed was changed.
inline Result set(const Place& at, bool on)
{
    Com com;
    const auto found = scan(at);
    const auto path = at.folder + L"\\" + link_name;
    const std::wstring note =
        found.manual ? L"Another startup item for FrameRelay exists and was left unchanged. "
                       L"Only one copy runs at a time."
                     : L"";
    if (!on) {
        if (found.own == Own::changed)
            return {false, L"The startup shortcut was changed outside FrameRelay, so it was "
                           L"left in place."};
        if (found.own == Own::ours || found.own == Own::moved) {
            if (!DeleteFileW(path.c_str())) {
                const DWORD error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND)
                    return {false, L"Could not remove the startup shortcut" + code(error)};
            }
        }
        return {true, note};
    }
    if (found.manual)
        return {false, L"A manual startup entry already exists. No second entry was added."};
    if (at.exe.size() >= MAX_PATH || path.size() >= MAX_PATH)
        return {false, L"The shortcut path is too long."};
    // A stale disabled record may outlive the link. Allow registration so
    // Windows lists it again. Never write Windows StartupApproved settings.
    const Result registered{true, found.disabled ?
        L"Shortcut registered. Windows has disabled it. Enable FrameRelay in Startup apps to run at sign-in." : L""};
    switch (found.own) {
    case Own::ours:
        return registered;
    case Own::changed:
        return {false, L"The existing shortcut was modified. It was left unchanged."};
    case Own::foreign:
        return {false, L"A FrameRelay.lnk in the Startup folder was not created by "
                       L"FrameRelay. It was left unchanged."};
    case Own::moved:
    case Own::none:
        break;
    }
    // Publish only a fully written and verified link. A failed move must
    // leave the old shortcut intact, including when its target has moved.
    wchar_t temp[MAX_PATH]{};
    const auto parent = at.folder.substr(0, at.folder.find_last_of(L"\\/"));
    if (parent.empty() || parent == at.folder ||
        !GetTempFileNameW(parent.c_str(), L"FRS", 0, temp))
        return {false, L"Could not create a temporary shortcut" + code(GetLastError())};
    const auto staging = std::wstring(temp) + L".lnk";
    if (!MoveFileW(temp, staging.c_str())) {
        const auto error = GetLastError();
        DeleteFileW(temp);
        return {false, L"Could not stage the shortcut" + code(error)};
    }
    const HRESULT hr = save_link(staging, at.exe, marker, L"", false);
    const auto check = read_link(staging);
    if (FAILED(hr) || !check.ok || check.description != marker || !check.args.empty() ||
        !same_file(check.target, at.exe)) {
        DeleteFileW(staging.c_str());
        return {false, L"Could not write and verify the startup shortcut."};
    }
    if (scan(at, false).own != found.own ||
        !MoveFileExW(staging.c_str(), path.c_str(), found.own == Own::moved ? MOVEFILE_REPLACE_EXISTING : 0)) {
        DeleteFileW(staging.c_str());
        return {false, L"Could not install the startup shortcut. Check the Startup folder."};
    }
    return registered;
}

// Explorer records Startup apps settings here; an odd first byte means off.
inline bool disabled_in_windows()
{
    BYTE data[64]{};
    DWORD size = sizeof data;
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\"
                     L"StartupApproved\\StartupFolder",
                     link_name, RRF_RT_REG_BINARY, nullptr, data, &size) != ERROR_SUCCESS)
        return false;
    return size > 0 && (data[0] & 1);
}

inline bool real_place(Place& at)
{
    PWSTR folder = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &folder);
    if (SUCCEEDED(hr))
        at.folder = folder;
    CoTaskMemFree(folder);
    if (FAILED(hr))
        return false;
    std::wstring exe(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!length || length >= exe.size())
        return false;
    exe.resize(length);
    at.exe = long_path(exe);
    at.disabled = disabled_in_windows;
    return true;
}

} // namespace startup
