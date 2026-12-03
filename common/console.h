// console.h - which console Lockhart presents to the game. Header-only.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace lh {

// The console Lockhart presents to the game: Series S unless LH_CONSOLE=X. The game sizes its
// memory, render resolution and streaming by it (xmem answers its ConsoleMode registry read),
// and the XOR swizzle modes depend on the console GPU's pipes. Series S needs about half the
// memory - what a 6 GB card can hold (VIctory's profile for this laptop does the same).
inline bool console_is_series_s() {
    static const bool s = [] {
        char v[8] = {};
        return !(GetEnvironmentVariableA("LH_CONSOLE", v, sizeof(v)) && (v[0] == 'X' || v[0] == 'x'));
    }();
    return s;
}
}  // namespace lh
