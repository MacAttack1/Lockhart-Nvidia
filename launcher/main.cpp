// lockhart.exe - sets up, checks and launches the game with Lockhart's replacement DLLs.
//
//   lockhart selftest                test Lockhart's DLLs on this PC (no game needed)
//   lockhart install <game folder>   copy Lockhart's DLLs into the game folder
//                                    (any Xbox DLLs already there are moved to _xbox_originals\)
//   lockhart check   <game folder>   list every function the game needs that Windows/Lockhart can't provide
//   lockhart run     <game folder>   check, then start the game; output goes to lockhart.log
//
// Options:  --exe <name>   game executable (default game_scarlett_master.exe)
//           --continue     unimplemented Xbox functions return 0 instead of stopping the game
//           --trace        log every memory call (large log; for diagnosing memory problems)
//           --magenta      every pixel shader paints magenta, clears paint green (black-screen diagnostic; LH_DEBUG_PS=1)
//           --triangle     as --magenta, and every vertex shader draws one triangle over the whole target (LH_DEBUG_PS=2)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <objbase.h>
#include <cstdio>
#include <cwctype>
#include <set>
#include <string>
#include <vector>

static const wchar_t* kShimDlls[] = {
#include "shims.inc"
};
// Lockhart DLLs that don't replace an Xbox DLL (loaded through xmem.dll's redirects).
static const wchar_t* kExtraDlls[] = {L"lockhart_xgameruntime.dll"};
// Microsoft's shader compiler, copied from the Windows SDK by the build (optional).
static const wchar_t* kCompilerDlls[] = {L"dxcompiler.dll", L"dxil.dll"};
static const wchar_t* kDefaultExe = L"game_scarlett_master.exe";

// ------------------------------------------------------------------ small helpers
static std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}
static std::wstring widen(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    for (size_t i = 0; i < s.size(); i++) w[i] = (unsigned char)s[i];
    return w;
}
static bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static std::wstring join(const std::wstring& a, const std::wstring& b) {
    return (!a.empty() && a.back() != L'\\' && a.back() != L'/') ? a + L"\\" + b : a + b;
}
static std::wstring exe_dir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/"));
}
static bool is_shim(const std::wstring& dll) {
    for (auto s : kShimDlls)
        if (lower(s) == lower(dll)) return true;
    return false;
}

// ------------------------------------------------------------------ PE import reader (from file, no loading)
struct Import {
    std::string dll;
    std::vector<std::string> names;  // "#N" for ordinals
};

static bool read_imports(const std::wstring& path, std::vector<Import>& out, std::string& err) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = "cannot open file"; return false; }
    LARGE_INTEGER size;
    GetFileSizeEx(f, &size);
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const uint8_t* b = m ? (const uint8_t*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : nullptr;
    bool ok = false;
    if (!b) { err = "cannot map file"; goto done; }
    {
        const uint64_t n = (uint64_t)size.QuadPart;
        auto dos = (const IMAGE_DOS_HEADER*)b;
        if (n < sizeof(*dos) || dos->e_magic != IMAGE_DOS_SIGNATURE) { err = "no MZ header (encrypted?)"; goto done; }
        auto nt = (const IMAGE_NT_HEADERS64*)(b + dos->e_lfanew);
        if ((uint64_t)dos->e_lfanew + sizeof(*nt) > n || nt->Signature != IMAGE_NT_SIGNATURE) { err = "no PE header"; goto done; }
        if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) { err = "not a 64-bit PE"; goto done; }
        auto sec = IMAGE_FIRST_SECTION(nt);
        const WORD nsec = nt->FileHeader.NumberOfSections;
        auto off = [&](DWORD rva) -> const uint8_t* {
            for (WORD i = 0; i < nsec; i++) {
                DWORD span = std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
                if (rva >= sec[i].VirtualAddress && rva < sec[i].VirtualAddress + span) {
                    DWORD o = rva - sec[i].VirtualAddress;
                    if (o >= sec[i].SizeOfRawData) return nullptr;
                    uint64_t fo = (uint64_t)sec[i].PointerToRawData + o;
                    return fo < n ? b + fo : nullptr;
                }
            }
            return nullptr;
        };
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        auto desc = dir.VirtualAddress ? (const IMAGE_IMPORT_DESCRIPTOR*)off(dir.VirtualAddress) : nullptr;
        for (; desc && desc->Name; desc++) {
            Import imp;
            auto name = (const char*)off(desc->Name);
            if (!name) break;
            imp.dll = name;
            auto th = (const uint64_t*)off(desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk);
            for (; th && *th; th++) {
                if (*th & IMAGE_ORDINAL_FLAG64) {
                    imp.names.push_back("#" + std::to_string(IMAGE_ORDINAL64(*th)));
                } else {
                    auto hn = (const IMAGE_IMPORT_BY_NAME*)off((DWORD)(*th & 0x7FFFFFFF));
                    imp.names.push_back(hn ? (const char*)hn->Name : "?");
                }
            }
            out.push_back(std::move(imp));
        }
        ok = true;
    }
done:
    if (b) UnmapViewOfFile(b);
    if (m) CloseHandle(m);
    CloseHandle(f);
    return ok;
}

// ------------------------------------------------------------------ check
static int check_environment(const std::wstring& game);
// Resolves each import the way Windows will: game folder first, then the system.
// DLLs found in the game folder are checked recursively (they may be Xbox builds too).
static int check(const std::wstring& game, const std::wstring& exe, bool verbose) {
    std::vector<std::wstring> todo{join(game, exe)};
    std::set<std::wstring> seen;
    int missing_funcs = 0, missing_dlls = 0;
    while (!todo.empty()) {
        std::wstring path = todo.back();
        todo.pop_back();
        if (!seen.insert(lower(path)).second) continue;
        std::vector<Import> imps;
        std::string err;
        std::wstring shown = path.substr(path.find_last_of(L"\\/") + 1);
        if (!read_imports(path, imps, err)) {
            wprintf(L"  !! %s: %hs\n", shown.c_str(), err.c_str());
            missing_dlls++;
            continue;
        }
        wprintf(L"\n%s  (%zu DLLs)\n", shown.c_str(), imps.size());
        for (auto& imp : imps) {
            std::wstring dll = widen(imp.dll);
            std::wstring local = join(game, dll);
            bool in_game = exists(local);
            const wchar_t* origin = is_shim(dll) ? L"lockhart" : (in_game ? L"game folder" : L"windows");
            if (is_shim(dll) && !in_game) {
                wprintf(L"  MISSING  %-45s Lockhart DLL not installed - run: lockhart install\n", dll.c_str());
                missing_dlls++;
                continue;
            }
            HMODULE h = in_game ? LoadLibraryExW(local.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES)
                                : LoadLibraryExW(dll.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
            if (!h) {
                wprintf(L"  MISSING  %-45s (%s) not found on this PC\n", dll.c_str(), origin);
                missing_dlls++;
                continue;
            }
            if (in_game && !is_shim(dll)) todo.push_back(local);
            int bad = 0;
            for (auto& fn : imp.names) {
                FARPROC p = fn[0] == '#' ? GetProcAddress(h, MAKEINTRESOURCEA(atoi(fn.c_str() + 1)))
                                         : GetProcAddress(h, fn.c_str());
                if (!p) {
                    if (!bad) wprintf(L"  MISSING  %-45s (%s):\n", dll.c_str(), origin);
                    wprintf(L"             %hs\n", fn.c_str());
                    bad++;
                }
            }
            missing_funcs += bad;
            if (!bad && verbose) wprintf(L"  ok       %-45s %zu functions (%s)\n", dll.c_str(), imp.names.size(), origin);
            FreeLibrary(h);
        }
    }
    wprintf(L"\nResult: %d missing DLLs, %d missing functions.\n", missing_dlls, missing_funcs);
    int env_problems = check_environment(game);
    return (missing_dlls || missing_funcs || env_problems) ? 1 : 0;
}


// ------------------------------------------------------------------ PC prerequisites
static bool system_file(const wchar_t* name) {
    wchar_t p[MAX_PATH];
    GetSystemDirectoryW(p, MAX_PATH);
    return exists(join(p, name));
}

static int check_environment(const std::wstring& game) {
    int problems = 0;
    wprintf(L"\nPC prerequisites:\n");
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{sizeof(v)};
    if (auto f = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) f(&v);
    bool winok = v.dwMajorVersion > 10 || (v.dwMajorVersion == 10 && v.dwBuildNumber >= 17134);
    wprintf(L"  %-8s Windows %lu.%lu build %lu %s\n", winok ? L"ok" : L"PROBLEM", v.dwMajorVersion, v.dwMinorVersion,
            v.dwBuildNumber, winok ? L"" : L"(Windows 10 version 1803 or newer is required)");
    problems += !winok;
    struct Req { const wchar_t* file; const wchar_t* what; const wchar_t* fix; bool required; };
    const Req reqs[] = {
        {L"xgameruntime.dll", L"Gaming Runtime (Gaming Services)", L"install the Xbox app from the Microsoft Store and sign in once", true},
        {L"GameInput.dll", L"GameInput (controller input)", L"install the GameInput redistributable (Microsoft.GameInput)", true},
        {L"d3d12.dll", L"Direct3D 12", L"update Windows", true},
        {L"vcruntime140.dll", L"Visual C++ 2015-2022 runtime", L"install the Microsoft Visual C++ Redistributable (x64)", false},
    };
    for (auto& r : reqs) {
        bool ok = system_file(r.file);
        wprintf(L"  %-8s %s%s%s\n", ok ? L"ok" : (r.required ? L"PROBLEM" : L"note"), r.what, ok ? L"" : L" - ",
                ok ? L"" : r.fix);
        if (!ok && r.required) problems++;
    }
    const wchar_t* configs[] = {L"MicrosoftGame.config", L"appxmanifest.xml", L"AppxManifest.xml"};
    bool any = false;
    for (auto c : configs)
        if (exists(join(game, c))) {
            wprintf(L"  ok       game folder has %s\n", c);
            any = true;
        }
    if (!any) wprintf(L"  note     no MicrosoftGame.config in the game folder (the Gaming Runtime may need it)\n");
    bool proxy = exists(join(game, L"lockhart_xgameruntime.dll"));
    wprintf(L"  %-8s Lockhart Gaming Runtime pass-through %s\n", proxy ? L"ok" : L"note",
            proxy ? L"installed" : L"not installed (run: lockhart install)");
    return problems;
}

// ------------------------------------------------------------------ icon
// lockhart_logo.png if the user put one in the game folder (or beside lockhart.exe), else the
// game's own logo from the dump (xbs_logo_*.png beside the exe), as an icon: 256, 64, 48, 32
// and 16 pixels, each a PNG (Windows reads PNG icon images). Written to the game folder (the
// game window's icon) and beside lockhart.exe (the next build puts it on the exe). Nothing of
// the game's is committed or shipped: the icon is made on this PC from the user's own dump.
static bool png_scaled(IWICImagingFactory* f, IWICBitmapSource* src, UINT size, std::vector<uint8_t>& out) {
    IWICBitmapScaler* sc = nullptr;
    IWICFormatConverter* cv = nullptr;
    IStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    bool ok = SUCCEEDED(f->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(src, size, size, WICBitmapInterpolationModeFant)) &&
              SUCCEEDED(f->CreateFormatConverter(&cv)) &&
              SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
              SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &st)) && SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
              SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
              SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(size, size));
    if (ok) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(fr->SetPixelFormat(&fmt)) && SUCCEEDED(fr->WriteSource(cv, nullptr)) && SUCCEEDED(fr->Commit()) &&
             SUCCEEDED(enc->Commit());
    }
    if (ok) {
        HGLOBAL g = nullptr;
        ok = SUCCEEDED(GetHGlobalFromStream(st, &g)) && g;
        if (ok) {
            STATSTG ss{};
            st->Stat(&ss, STATFLAG_NONAME);
            const uint8_t* p = (const uint8_t*)GlobalLock(g);
            ok = p != nullptr;
            if (ok) out.assign(p, p + (size_t)ss.cbSize.QuadPart);
            GlobalUnlock(g);
        }
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (cv) cv->Release();
    if (sc) sc->Release();
    return ok && !out.empty();
}
static void make_icon(const std::wstring& game) {
    // A picture of the user's own choosing first: lockhart_logo.png (PNG, transparent background
    // welcome) in the game folder or beside lockhart.exe; else the dump's store logo.
    std::wstring logo;
    for (const std::wstring& at : {join(game, L"lockhart_logo.png"), join(exe_dir(), L"lockhart_logo.png")})
        if (logo.empty() && exists(at)) logo = at;
    for (const wchar_t* name : {L"xbs_logo_480.png", L"xbs_logo_store.png", L"xbs_logo_150.png", L"xbs_logo_44.png"})
        if (logo.empty() && exists(join(game, name))) logo = join(game, name);
    if (logo.empty()) {
        wprintf(L"  note     no xbs_logo_*.png in the game folder - Lockhart keeps its plain icon\n");
        return;
    }
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    std::vector<std::vector<uint8_t>> pngs;
    const UINT sizes[] = {256, 64, 48, 32, 16};
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(logo.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr))) {
        for (UINT s : sizes) {
            std::vector<uint8_t> png;
            if (!png_scaled(f, fr, s, png)) break;
            pngs.push_back(std::move(png));
        }
    }
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (f) f->Release();
    if (SUCCEEDED(init)) CoUninitialize();
    if (pngs.size() != sizeof(sizes) / sizeof(sizes[0])) {
        wprintf(L"  note     could not read %s as an image - Lockhart keeps its plain icon\n", logo.c_str());
        return;
    }
    // ICONDIR, then an ICONDIRENTRY per image (width/height 0 means 256), then the images.
    std::vector<uint8_t> ico;
    auto u16 = [&](uint16_t v) { ico.push_back((uint8_t)v), ico.push_back((uint8_t)(v >> 8)); };
    auto u32 = [&](uint32_t v) { u16((uint16_t)v), u16((uint16_t)(v >> 16)); };
    u16(0), u16(1), u16((uint16_t)pngs.size());
    uint32_t at = 6 + 16 * (uint32_t)pngs.size();
    for (size_t i = 0; i < pngs.size(); i++) {
        ico.push_back((uint8_t)(sizes[i] >= 256 ? 0 : sizes[i]));
        ico.push_back((uint8_t)(sizes[i] >= 256 ? 0 : sizes[i]));
        ico.push_back(0), ico.push_back(0);
        u16(1), u16(32);
        u32((uint32_t)pngs[i].size()), u32(at);
        at += (uint32_t)pngs[i].size();
    }
    for (auto& p : pngs) ico.insert(ico.end(), p.begin(), p.end());
    int written = 0;
    for (const std::wstring& to : {join(game, L"lockhart.ico"), join(exe_dir(), L"lockhart.ico")}) {
        HANDLE h = CreateFileW(to.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD w = 0;
        if (h != INVALID_HANDLE_VALUE && WriteFile(h, ico.data(), (DWORD)ico.size(), &w, nullptr) && w == ico.size()) written++;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    wprintf(L"  icon     made from %s (%d of 2 places) - build once more to put it on lockhart.exe\n", logo.c_str(), written);
}

// ------------------------------------------------------------------ install
static int install(const std::wstring& game) {
    std::wstring src = join(exe_dir(), L"shims");
    std::wstring backup = join(game, L"_xbox_originals");
    // The first install moves any same-named Xbox DLLs from the dump into _xbox_originals\.
    // After that a marker file exists and installs just overwrite Lockhart's own DLLs.
    std::wstring marker = join(game, L".lockhart_installed");
    const bool first = !exists(marker);
    int copied = 0;
    for (auto dll : kShimDlls) {
        std::wstring from = join(src, dll), to = join(game, dll);
        if (!exists(from)) { wprintf(L"  !! %s not built (expected in %s)\n", dll, src.c_str()); return 1; }
        if (first && exists(to)) {
            CreateDirectoryW(backup.c_str(), nullptr);
            std::wstring keep = join(backup, dll);
            if (!exists(keep) && !MoveFileW(to.c_str(), keep.c_str())) {
                wprintf(L"  !! could not back up %s (error %lu)\n", dll, GetLastError());
                return 1;
            }
            wprintf(L"  backed up original %s -> _xbox_originals\\\n", dll);
        }
        if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
            wprintf(L"  !! copy failed for %s (error %lu)\n", dll, GetLastError());
            return 1;
        }
        copied++;
    }
    {
        // The dump's own Bink player runs as is (shims/lh_bink loads it under this name and
        // points the game's Bink imports at it).
        std::wstring orig = join(backup, L"Bink2Scarlett.dll"), to = join(game, L"Bink2Scarlett_xbox.dll");
        if (exists(orig)) {
            if (CopyFileW(orig.c_str(), to.c_str(), FALSE)) {
                wprintf(L"  copied the dump's Bink2Scarlett.dll -> Bink2Scarlett_xbox.dll (movies)\n");
                copied++;
            } else {
                wprintf(L"  !! could not copy the dump's Bink2Scarlett.dll (error %lu) - no movies\n", GetLastError());
            }
        } else {
            wprintf(L"  note     _xbox_originals\\Bink2Scarlett.dll not found - no movies\n");
        }
    }
    for (auto dll : kExtraDlls) {
        std::wstring from = join(src, dll), to = join(game, dll);
        if (!exists(from)) { wprintf(L"  !! %s not built (expected in %s)\n", dll, src.c_str()); return 1; }
        if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
            wprintf(L"  !! copy failed for %s (error %lu)\n", dll, GetLastError());
            return 1;
        }
        copied++;
    }
    // Optional: Microsoft's shader compiler (from the Windows SDK at build time), for the geometry
    // stage of rectangle draws. Without it those draws are skipped.
    for (auto dll : kCompilerDlls) {
        std::wstring from = join(src, dll), to = join(game, dll);
        if (!exists(from)) {
            wprintf(L"  note     %s not found beside the shims - rectangle draws will be skipped\n", dll);
            continue;
        }
        if (first && exists(to)) {
            CreateDirectoryW(backup.c_str(), nullptr);
            std::wstring keep = join(backup, dll);
            if (!exists(keep)) MoveFileW(to.c_str(), keep.c_str());
        }
        if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
            wprintf(L"  !! copy failed for %s (error %lu)\n", dll, GetLastError());
            return 1;
        }
        copied++;
    }
    make_icon(game);
    HANDLE h = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    wprintf(L"Installed %d Lockhart DLLs into %s\n", copied, game.c_str());
    return 0;
}

// ------------------------------------------------------------------ run
static int run(const std::wstring& game, const std::wstring& exe, bool cont, bool trace) {
    wprintf(L"Pre-flight check:\n");
    if (check(game, exe, false) != 0)
        wprintf(L"\nSome pieces are missing; starting anyway so the log shows how far it gets.\n");

    std::wstring log = join(game, L"lockhart.log");
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"LH_LOG", log.c_str());
    SetEnvironmentVariableW(L"LH_CONTINUE", cont ? L"1" : nullptr);
    SetEnvironmentVariableW(L"LH_XMEM_TRACE", trace ? L"1" : nullptr);
    wchar_t v[8] = {};
    if (GetEnvironmentVariableW(L"LH_DEBUG_PS", v, 8) && v[0] == L'1')
        wprintf(L"Diagnostic on: every pixel shader paints magenta, clears paint green (--magenta)\n");
    if (GetEnvironmentVariableW(L"LH_DEBUG_PS", v, 8) && v[0] == L'2')
        wprintf(L"Diagnostic on: every draw is one magenta triangle over the whole target, clears paint green (--triangle)\n");

    std::wstring cmd = L"\"" + join(game, exe) + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, game.c_str(), &si, &pi)) {
        wprintf(L"\nWindows refused to start the game (error %lu).\n", GetLastError());
        return 1;
    }
    wprintf(L"\nGame started (pid %lu). Waiting for it to exit...\n", pi.dwProcessId);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    wprintf(L"Game exited with code 0x%08lX%s\n", code,
            code == 0xC0DE ? L" (stopped at an unimplemented Xbox function)" :
            code == 0xC0000135 ? L" (a DLL is missing)" :
            code == 0xC0000139 ? L" (a function is missing from a DLL)" :
            code == 0xC0000005 ? L" (crash: access violation)" : L"");
    // Show the end of the log right here.
    HANDLE f = CreateFileW(log.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        GetFileSizeEx(f, &sz);
        const LONGLONG want = 6000;
        LARGE_INTEGER pos{};
        pos.QuadPart = sz.QuadPart > want ? sz.QuadPart - want : 0;
        SetFilePointerEx(f, pos, nullptr, FILE_BEGIN);
        std::string text((size_t)(sz.QuadPart - pos.QuadPart), '\0');
        DWORD got = 0;
        ReadFile(f, text.data(), (DWORD)text.size(), &got, nullptr);
        CloseHandle(f);
        text.resize(got);
        size_t start = 0;
        int lines = 0;
        for (size_t i = text.size(); i > 0; i--)
            if (text[i - 1] == '\n' && ++lines > 30) { start = i; break; }
        wprintf(L"\n---- last lines of lockhart.log ----\n%hs\n", text.c_str() + start);
    }
    wprintf(L"Full log: %s\n", log.c_str());
    return 0;
}

// ------------------------------------------------------------------ main
int selftest(const std::wstring& shim_dir);  // selftest.cpp

int wmain(int argc, wchar_t** argv) {
    std::wstring cmdname = argc > 1 ? lower(argv[1]) : L"";
    if (cmdname == L"selftest") return selftest(join(exe_dir(), L"shims"));
    std::wstring game, exe = kDefaultExe;
    bool cont = false, verbose = false, trace = false;
    for (int i = 2; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--exe" && i + 1 < argc) exe = argv[++i];
        else if (a == L"--continue") cont = true;
        else if (a == L"--verbose") verbose = true;
        else if (a == L"--trace") trace = true;
        else if (a == L"--magenta") SetEnvironmentVariableW(L"LH_DEBUG_PS", L"1");
        else if (a == L"--triangle") SetEnvironmentVariableW(L"LH_DEBUG_PS", L"2");
        else game = a;
    }
    if (cmdname.empty() || game.empty()) {
        wprintf(L"Lockhart - run the Xbox Series build on PC\n\n"
                L"  lockhart selftest                 (tests Lockhart on this PC, no game needed)\n"
                L"  lockhart install <game folder>\n"
                L"  lockhart check   <game folder> [--verbose]\n"
                L"  lockhart run     <game folder> [--continue] [--trace] [--magenta | --triangle]\n"
                L"Options: --exe <name>  (default %s)\n", kDefaultExe);
        return 2;
    }
    if (!exists(join(game, exe))) {
        wprintf(L"Can't find %s in %s\n", exe.c_str(), game.c_str());
        return 1;
    }
    if (cmdname == L"install") return install(game);
    if (cmdname == L"check") return check(game, exe, verbose);
    if (cmdname == L"run") return run(game, exe, cont, trace);
    wprintf(L"Unknown command: %s\n", cmdname.c_str());
    return 2;
}
