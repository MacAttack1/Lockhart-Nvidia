// lockhart_xgameruntime.dll - logging pass-through to the PC Gaming Runtime.
//
// The game's statically linked GDK stub (game+0x55e29dc) loads xgameruntime.dll with
// LoadLibraryExW and resolves six entry points by name: InitializeApiImpl, InitializeApiImplEx,
// InitializeApiImplEx2, QueryApiImpl, UninitializeApiImpl and XErrorReport. Every X* API
// (XSystem, XUser, XStore, XGameSave, ...) then goes through interfaces returned by QueryApiImpl.
//
// xmem.dll redirects that LoadLibraryExW to this DLL. We load the real runtime from System32
// (installed with Gaming Services / the Xbox app) and forward every call unchanged, logging the
// arguments and results. Each entry point takes at most four integer/pointer arguments in the
// game's call sites (e.g. InitializeApiImplEx2(0x633600002712, 0x65f400001edd, flags, ptr)),
// so a four-register pass-through is exact on x64.
//
// This is the place to later override specific APIs (device type = Series S, licensing, saves).
#include "stub_runtime.h"

bool lh_xuser_query(const void* provider, const void* iid, void** out, uint64_t (*realQuery)(uint64_t, uint64_t, uint64_t, uint64_t));

namespace {

typedef uint64_t (*Fn4)(uint64_t, uint64_t, uint64_t, uint64_t);

HMODULE real_runtime() {
    static HMODULE m = [] {
        HMODULE h = LoadLibraryExW(L"xgameruntime.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (h) {
            wchar_t p[MAX_PATH];
            GetModuleFileNameW(h, p, MAX_PATH);
            lh::log("xgameruntime: forwarding to %ls", p);
        } else {
            lh::log("xgameruntime: the PC Gaming Runtime is NOT installed (error %lu). Install the Xbox app / "
                    "Gaming Services.", GetLastError());
        }
        return h;
    }();
    return m;
}

Fn4 resolve(const char* name) {
    HMODULE h = real_runtime();
    Fn4 f = h ? (Fn4)GetProcAddress(h, name) : nullptr;
    if (h && !f) lh::log("xgameruntime: real runtime has no export %s", name);
    return f;
}

void guid_text(uint64_t p, char* out, size_t n) {
    auto g = (const uint8_t*)p;
    if (!g || IsBadReadPtr(g, 16)) {
        _snprintf_s(out, n, _TRUNCATE, "0x%llx", (unsigned long long)p);
        return;
    }
    _snprintf_s(out, n, _TRUNCATE, "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", *(const unsigned long*)g,
                *(const unsigned short*)(g + 4), *(const unsigned short*)(g + 6), g[8], g[9], g[10], g[11], g[12],
                g[13], g[14], g[15]);
}

volatile LONG g_queryLogs = 0;
constexpr uint64_t E_GAMERUNTIME_NOT_INSTALLED = 0x89240101;

}  // namespace

#define LH_FORWARD_INIT(Name)                                                                       \
    extern "C" uint64_t lh_##Name(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {                 \
        static Fn4 f = resolve(#Name);                                                              \
        if (!f) return E_GAMERUNTIME_NOT_INSTALLED;                                                 \
        uint64_t r = f(a, b, c, d);                                                                 \
        lh::log("xgameruntime: " #Name "(0x%llx, 0x%llx, 0x%llx, 0x%llx) -> 0x%08llx%s", a, b, c, d, \
                r & 0xFFFFFFFF, ((int32_t)r < 0) ? "  FAILED" : "");                               \
        return r;                                                                                   \
    }

LH_EXPORT(lh_InitializeApiImpl, "InitializeApiImpl")
LH_FORWARD_INIT(InitializeApiImpl)
LH_EXPORT(lh_InitializeApiImplEx, "InitializeApiImplEx")
LH_FORWARD_INIT(InitializeApiImplEx)
LH_EXPORT(lh_InitializeApiImplEx2, "InitializeApiImplEx2")
LH_FORWARD_INIT(InitializeApiImplEx2)

LH_EXPORT(lh_QueryApiImpl, "QueryApiImpl")
extern "C" uint64_t lh_QueryApiImpl(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    static Fn4 f = resolve("QueryApiImpl");
    if (!f) return E_GAMERUNTIME_NOT_INSTALLED;
    // The user areas are Lockhart's (xuser.cpp): one offline local user, no sign-in window.
    if (lh_xuser_query((const void*)a, (const void*)b, (void**)c, f)) {
        static volatile LONG n = 0;
        if (InterlockedIncrement(&n) <= 20) {
            char g1[64], g2[64];
            guid_text(a, g1, sizeof(g1));
            guid_text(b, g2, sizeof(g2));
            lh::log("xgameruntime: QueryApiImpl(%s, %s) -> Lockhart's XUser", g1, g2);
        }
        return S_OK;
    }
    uint64_t r = f(a, b, c, d);
    if (InterlockedIncrement(&g_queryLogs) <= 300) {
        char g1[64], g2[64];
        guid_text(a, g1, sizeof(g1));
        guid_text(b, g2, sizeof(g2));
        void* out = (c && !IsBadReadPtr((void*)c, 8)) ? *(void**)c : nullptr;
        lh::log("xgameruntime: QueryApiImpl(%s, %s) -> 0x%08llx, interface %p%s", g1, g2, r & 0xFFFFFFFF, out,
                ((int32_t)r < 0) ? "  FAILED" : "");
    }
    return r;
}

LH_EXPORT(lh_UninitializeApiImpl, "UninitializeApiImpl")
extern "C" uint64_t lh_UninitializeApiImpl(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    static Fn4 f = resolve("UninitializeApiImpl");
    lh::log("xgameruntime: UninitializeApiImpl");
    return f ? f(a, b, c, d) : 0;
}

LH_EXPORT(lh_XErrorReport, "XErrorReport")
extern "C" uint64_t lh_XErrorReport(uint64_t hr, uint64_t msg, uint64_t c, uint64_t d) {
    const char* text = (msg && !IsBadReadPtr((void*)msg, 1)) ? (const char*)msg : "";
    lh::log("xgameruntime: XErrorReport(0x%08llx, \"%.300s\")", hr & 0xFFFFFFFF, text);
    static Fn4 f = resolve("XErrorReport");
    return f ? f(hr, msg, c, d) : 0;
}
