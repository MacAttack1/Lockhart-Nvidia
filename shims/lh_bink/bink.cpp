// lh_bink - the game's own Bink player.
//
// Bink2Scarlett.dll from the dump is ordinary x64 Windows code (RAD's Bink 2 player); VIctory
// runs the title's own copy and only wraps a few exports. Lockhart's Bink2Scarlett.dll was soft
// stubs (every call returns 0, so BinkOpenWithOptions gives the game no movie). Now, at load:
//   * the original - copied by `lockhart install` from _xbox_originals\Bink2Scarlett.dll to
//     Bink2Scarlett_xbox.dll in the game folder - is loaded (its own imports resolve against
//     Windows and Lockhart's DLLs, already loaded under their Xbox names);
//   * the game's import slots for Bink2Scarlett.dll are pointed at the original's exports, so the
//     game calls the real player from its very first call (BinkSetOSFileCallbacks: movies are
//     read through the game's own file callbacks, from movies.rpf).
// If the original is missing or will not load, the stubs stay (logged, with every import of the
// original Windows/Lockhart cannot provide). LH_BINK=stub keeps the stubs on purpose.
#include "stub_runtime.h"
#include <cstdio>
#include <string>

namespace {
std::wstring game_folder() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    wchar_t* slash = wcsrchr(p, L'\\');
    if (slash) *slash = 0;
    return p;
}

// What in the original's import table cannot be resolved (only when it failed to load).
void report_missing_imports(const std::wstring& path) {
    HMODULE m = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m) {
        lh::log("Bink: %ls cannot even be mapped (error %lu)", path.c_str(), GetLastError());
        return;
    }
    auto base = (uint8_t*)m;
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int missing = 0;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); dir.VirtualAddress && d->Name; d++) {
        const char* dll = (const char*)(base + d->Name);
        HMODULE dep = LoadLibraryA(dll);
        if (!dep) {
            lh::log("Bink: the original imports %s, which cannot be loaded (error %lu)", dll, GetLastError());
            missing++;
            continue;
        }
        for (auto t = (IMAGE_THUNK_DATA64*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk)); t->u1.AddressOfData;
             t++) {
            FARPROC f;
            char name[160];
            if (IMAGE_SNAP_BY_ORDINAL64(t->u1.Ordinal)) {
                f = GetProcAddress(dep, (LPCSTR)(uintptr_t)IMAGE_ORDINAL64(t->u1.Ordinal));
                snprintf(name, sizeof(name), "#%llu", (unsigned long long)IMAGE_ORDINAL64(t->u1.Ordinal));
            } else {
                auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + t->u1.AddressOfData);
                f = GetProcAddress(dep, (const char*)ibn->Name);
                snprintf(name, sizeof(name), "%s", (const char*)ibn->Name);
            }
            if (!f && ++missing <= 40) lh::log("Bink: the original imports %s!%s, which is not there", dll, name);
        }
    }
    lh::log("Bink: %d imports of the original cannot be resolved", missing);
    FreeLibrary(m);
}

// Points the game's import slots for Bink2Scarlett.dll at `real`'s exports.
int patch_game_imports(HMODULE real) {
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int patched = 0, missing = 0;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); dir.VirtualAddress && d->Name; d++) {
        if (_stricmp((const char*)(base + d->Name), "Bink2Scarlett.dll") != 0) continue;
        auto names = (IMAGE_THUNK_DATA64*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        auto slots = (IMAGE_THUNK_DATA64*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            FARPROC f = IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)
                            ? GetProcAddress(real, (LPCSTR)(uintptr_t)IMAGE_ORDINAL64(names->u1.Ordinal))
                            : GetProcAddress(real, (const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name);
            if (!f) {
                if (++missing <= 8)
                    lh::log("Bink: the original has no %s - that import stays a stub",
                            IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)
                                ? "(ordinal)"
                                : (const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name);
                continue;
            }
            DWORD old;
            if (VirtualProtect(&slots->u1.Function, 8, PAGE_READWRITE, &old)) {
                slots->u1.Function = (ULONGLONG)f;
                VirtualProtect(&slots->u1.Function, 8, old, &old);
                patched++;
            }
        }
    }
    return patched;
}

void use_original() {
    char mode[16] = {};
    if (GetEnvironmentVariableA("LH_BINK", mode, sizeof(mode)) && _stricmp(mode, "stub") == 0) {
        lh::log("Bink: LH_BINK=stub - no movies");
        return;
    }
    const std::wstring path = game_folder() + L"\\Bink2Scarlett_xbox.dll";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        lh::log("Bink: %ls not found - run `lockhart install` again (it copies the dump's Bink2Scarlett.dll there); no movies",
                path.c_str());
        return;
    }
    HMODULE real = LoadLibraryW(path.c_str());
    if (!real) {
        lh::log("Bink: the game's Bink2Scarlett.dll did not load (error %lu) - no movies", GetLastError());
        report_missing_imports(path);
        return;
    }
    const int n = patch_game_imports(real);
    lh::log("Bink: the game's own Bink player is used (%d imports pointed at it)", n);
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) use_original();
    return TRUE;
}
