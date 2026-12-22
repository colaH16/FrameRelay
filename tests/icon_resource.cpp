#include "../windows/app_icon.hpp"
#include <cstring>
#include <initializer_list>

// AC-036. Check the icon group and both system sizes in the standalone sender.
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 1;
    // Maps the real EXE as data; nothing in it executes.
    const HMODULE exe = LoadLibraryExW(argv[1], nullptr,
        LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!exe) return 2;

    const int result = [exe] {
        const HRSRC found = FindResourceW(exe, MAKEINTRESOURCEW(IDI_FRAMERELAY), RT_GROUP_ICON);
        if (!found) return 3;
        const HGLOBAL loaded = LoadResource(exe, found);
        const auto* data = loaded ? static_cast<const BYTE*>(LockResource(loaded)) : nullptr;
        const DWORD size = SizeofResource(exe, found);
        if (!data || size < 6) return 4;

        // GRPICONDIR: three WORDs, then 14-byte entries starting with the width.
        WORD header[3]{};
        std::memcpy(header, data, sizeof header);
        if (header[0] != 0 || header[1] != 1 || size < 6u + 14u * header[2]) return 5;
        for (const int wanted : {16, 20, 24, 32, 40, 48, 64, 256}) {
            bool present = false;
            for (WORD i = 0; i < header[2]; ++i) {
                const BYTE width = data[6u + 14u * i];
                const BYTE height = data[7u + 14u * i];
                if (width == height && (width ? width : 256) == wanted) present = true;  // 0 encodes 256
            }
            if (!present) return 6;
        }

        if (!fr::load_app_icon(exe, SM_CXICON, SM_CYICON)) return 7;
        if (!fr::load_app_icon(exe, SM_CXSMICON, SM_CYSMICON)) return 8;
        return 0;
    }();
    FreeLibrary(exe);
    return result;
}
