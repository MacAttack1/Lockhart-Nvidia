// lh_gameinput - the game imports GameInput.dll by ordinal 1 (GameInputCreate).
// PC has the same API through the GameInput redistributable, so forward to it.
//
// Because this DLL is named GameInput.dll, anything else in the process that asks Windows for
// "GameInput.dll" gets this module. So the named entry points are exported too and forwarded:
//   GameInputCreate(IGameInput**)                 - original API (v0), also ordinal 1
//   GameInputInitialize(REFIID riid, void** ppv)  - GameInput v1+ API
// Risk to verify: the Xbox title may expect a newer IGameInput interface than the installed PC
// runtime provides; failures are logged with their HRESULT.
#include "stub_runtime.h"

namespace {
HMODULE real_gameinput() {
    static HMODULE m = [] {
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat_s(path, L"\\GameInput.dll");
        HMODULE h = LoadLibraryW(path);
        if (!h) lh::log("GameInput: PC runtime not found (%ls). Run: winget install Microsoft.GameInput", path);
        return h;
    }();
    return m;
}
}  // namespace

LH_EXPORT(lh_GameInputCreate, "#1")
LH_EXPORT(lh_GameInputCreate, "GameInputCreate")
extern "C" HRESULT WINAPI lh_GameInputCreate(void** out) {
    typedef HRESULT(WINAPI * Fn)(void**);
    static Fn real = real_gameinput() ? (Fn)GetProcAddress(real_gameinput(), "GameInputCreate") : nullptr;
    if (!real) {
        lh::log("GameInputCreate: not available in the PC runtime");
        if (out) *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT hr = real(out);
    lh::log("GameInputCreate -> 0x%08lX", (unsigned long)hr);
    return hr;
}

LH_EXPORT(lh_GameInputInitialize, "GameInputInitialize")
extern "C" HRESULT WINAPI lh_GameInputInitialize(const void* riid, void** out) {
    typedef HRESULT(WINAPI * Fn)(const void*, void**);
    static Fn real = real_gameinput() ? (Fn)GetProcAddress(real_gameinput(), "GameInputInitialize") : nullptr;
    if (!real) {
        if (out) *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT hr = real(riid, out);
    lh::log("GameInputInitialize -> 0x%08lX", (unsigned long)hr);
    return hr;
}
