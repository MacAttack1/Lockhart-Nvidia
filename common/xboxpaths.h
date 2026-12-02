// xboxpaths.h - translate Xbox GameOS drive paths to folders on the PC.
//
// On Xbox Series the title sees its own package as G:\ (the game asks for "G:\appdata0.rpf"
// and "G://settings/") and temporary storage as T:\ (crash dumps go to "T:\<guid>.dmp").
// Neither drive exists on a PC, and a PC may have real drives with those letters, so only these
// Xbox locations are translated:
//   G:\...            -> <game folder>\...
//   T:\...            -> <game folder>\_lockhart\temp\...
//   D:\LocalDumps\... -> <game folder>\_lockhart\LocalDumps\...   (dev-kit dump folder)
// Both '\' and '/' separators are accepted, and repeated separators are collapsed.
#pragma once
#include "lhlog.h"
#include <cwctype>
#include <string>

namespace lh {

inline const std::wstring& game_dir() {
    static std::wstring dir = [] {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(nullptr, p, MAX_PATH);
        std::wstring s(p);
        return s.substr(0, s.find_last_of(L"\\/"));
    }();
    return dir;
}

inline void ensure_dir(const std::wstring& d) {
    // create each level (CreateDirectoryW of the real function, not the game's redirected import)
    for (size_t i = 3; i <= d.size(); i++)
        if (i == d.size() || d[i] == L'\\') CreateDirectoryW(d.substr(0, i).c_str(), nullptr);
}

// Returns true and fills `out` when `in` is an Xbox path that we translate.
inline bool map_xbox_path(const wchar_t* in, std::wstring& out) {
    if (!in || !in[0] || in[1] != L':') return false;
    const wchar_t drive = (wchar_t)towupper(in[0]);
    const wchar_t* rest = in + 2;
    if (*rest && *rest != L'\\' && *rest != L'/') return false;  // "G:foo" (drive-relative): leave alone
    while (*rest == L'\\' || *rest == L'/') rest++;

    std::wstring root;
    if (drive == L'G') {
        root = game_dir();
    } else if (drive == L'T') {
        static std::wstring t = [] {
            std::wstring d = game_dir() + L"\\_lockhart\\temp";
            ensure_dir(d);
            return d;
        }();
        root = t;
    } else if (drive == L'D' && _wcsnicmp(rest, L"LocalDumps", 10) == 0 &&
               (rest[10] == 0 || rest[10] == L'\\' || rest[10] == L'/')) {
        static std::wstring d = [] {
            std::wstring x = game_dir() + L"\\_lockhart\\LocalDumps";
            ensure_dir(x);
            return x;
        }();
        root = d;
        rest += 10;
        while (*rest == L'\\' || *rest == L'/') rest++;
    } else {
        return false;
    }

    out = root;
    if (*rest) {
        out += L'\\';
        bool lastSep = false;
        for (const wchar_t* c = rest; *c; c++) {
            bool sep = (*c == L'\\' || *c == L'/');
            if (sep && lastSep) continue;
            out += sep ? L'\\' : *c;
            lastSep = sep;
        }
    }
    // Log the first few translations so the mapping is visible.
    static volatile LONG shown = 0;
    if (InterlockedIncrement(&shown) <= 10) log("path %ls -> %ls", in, out.c_str());
    return true;
}

// Map if it is an Xbox path, otherwise return the input unchanged.
inline const wchar_t* mapped(const wchar_t* in, std::wstring& storage) {
    return map_xbox_path(in, storage) ? storage.c_str() : in;
}

// ANSI variant: converts with the active code page, maps, converts back.
inline const char* mapped_a(const char* in, std::string& storage) {
    if (!in || !in[0] || in[1] != ':') return in;
    int n = MultiByteToWideChar(CP_ACP, 0, in, -1, nullptr, 0);
    if (n <= 0) return in;
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, in, -1, w.data(), n);
    std::wstring out;
    if (!map_xbox_path(w.c_str(), out)) return in;
    int m = WideCharToMultiByte(CP_ACP, 0, out.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (m <= 0) return in;
    storage.assign((size_t)m, '\0');
    WideCharToMultiByte(CP_ACP, 0, out.c_str(), -1, storage.data(), m, nullptr, nullptr);
    storage.resize((size_t)m - 1);
    return storage.c_str();
}

}  // namespace lh
