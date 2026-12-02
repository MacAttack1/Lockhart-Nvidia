# Lockhart

Run an Xbox Series X|S game from **your own dump** on a Windows PC, tuned for a
mid-range laptop (target: Intel i7-11800H + RTX 3060 Laptop 6 GB).

Lockhart is named after the Xbox Series S codename: the game ships memory settings for both
Series X ("Anaconda") and Series S ("Lockhart"), and the Series S profile is the one that fits a
6 GB GPU.

> This repo contains only Lockhart's own code. No game files, ever — `.gitignore` blocks them.
> You need your own decrypted dump.

## How it works

The game executable is a normal 64-bit Windows program (`game_scarlett_master.exe`, PE32+, x64).
Of its 587 imported functions, 477 come from ordinary Windows DLLs and run as-is. The other
**110** live in 12 Xbox-only DLLs. Lockhart builds a replacement for each one under the
**same file name** (`xmem.dll`, `d3d12_xs.dll`, …). Dropped into the game folder, Windows' own
loader picks them up, so there's no custom loader to break.

Every replacement function starts as a stub. When the game calls one that isn't written yet,
Lockhart logs it and stops with a message naming it — that's the next thing to implement.
See [`docs/import-map.md`](docs/import-map.md) for the full list and progress.

Status (see the import map for every function):

| Area | Xbox DLL | Status |
|---|---|---|
| Memory | `xmem.dll` | ✅ 12/12 — physical pages, aliasing, 64 KB / 2 MB pages, game allocator hooks |
| Online | `libHttpClient.GDK.dll` | ✅ 38/38 — offline mode, requests fail cleanly with "no network" |
| Input | `GameInput.dll` | ✅ own GameInput: XInput pads plus a keyboard pad (Enter/Space A, Backspace B, Esc Start, Tab View, arrows d-pad, WASD / IJKL sticks, Q/E shoulders, Z/C triggers) |
| Upscaling | `amd_fidelityfx_loader_xbox.dll` | ✅ reports "no upscaler" (documented ffx-api result) |
| Graphics | `d3d12_xs.dll` | 🟡 entry points done; the device is a probe that logs what the game needs |
| Storage | `XCRDAPI.dll` | 🟡 factory is a probe |
| Video | `Bink2Scarlett.dll` | 🟡 the dump's own Bink player (stubs if it cannot load) |
| Audio | `AcpHal.dll`, `xapu.dll`, `chad.dll` | ❌ next — required at startup |
| Textures | `xg_xs.dll` | 🟡 console texture layouts (GFX10.3 swizzle modes, mip tails) for sizes, copies and tiling; GPU upload of textures not done yet |
| Ray tracing | `XboxBvhBuilder.dll` | ❌ will be a no-op on the laptop profile |

Plus `lockhart_xgameruntime.dll`: a logging pass-through to the PC Gaming Runtime. The game loads
`xgameruntime.dll` itself; `xmem.dll` redirects that load here so every GDK call is visible.

**Diagnostics:** every crash or assert is logged with `game+0xRVA` and a stack trace, and the first
one also writes `lockhart_crash.dmp`. Unimplemented functions and probe methods log their caller.

## Build and run

**Follow [`BUILD-AND-RUN.md`](BUILD-AND-RUN.md)** for the full first-time steps. Start by double-clicking
`prereqs.bat`, which installs everything needed. In short:

Needs **Visual Studio 2022** with "Desktop development with C++" (includes CMake).

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
```

Output lands in `build\out\`: `lockhart.exe` plus `shims\*.dll`.

## Use

Work on a **copy** of your dump, not the original.

```bat
build\out\lockhart.exe selftest                :: tests Lockhart on this PC, no game needed
build\out\lockhart.exe install D:\Game_Copy     :: copies Lockhart's DLLs in; original Xbox DLLs go to _xbox_originals\
build\out\lockhart.exe check   D:\Game_Copy     :: lists anything Windows or Lockhart can't provide yet
build\out\lockhart.exe run     D:\Game_Copy     :: starts the game; see lockhart.log in the game folder
```

`run --continue` makes unimplemented functions return 0 instead of stopping, to see further
ahead (expect a crash soon after). `run --trace` logs every memory call.

## Tools

```bat
python tools\pe_inspect.py   <game exe> report.txt   :: headers, sections, TLS, imports
python tools\gen_import_map.py <game exe>            :: regenerate import map + shim stubs
```

To implement a function, add a `.cpp` file in its shim folder:

```cpp
#include "stub_runtime.h"
LH_EXPORT(lh_XMemFree, "XMemFree")
extern "C" void lh_XMemFree(void* p, uint64_t attributes) { /* ... */ }
```

then re-run `gen_import_map.py` and rebuild. The generator routes that export to your code and
stops generating its stub.

## Roadmap

1. **First light** — game process starts with all DLLs found; log shows the first Xbox call. ← *now*
2. **Audio** (`AcpHal`/`xapu`/`chad`) and **storage** (`XCRDAPI`) — get through boot to asset loading.
3. **Data converter** — one-time pass over the game data: Xbox textures → PC format, sized for 6 GB.
4. **Graphics** (`d3d12_xs`) — device, command lists, shader translation with a persistent cache.
5. **Audio, input, video** — playable.
6. **Laptop tuning** — Series S profile, FSR, frame pacing, stutter hunting.

## License

GPL-3.0-or-later (see `LICENSE`). The console texture layout code (`common/xtexture.h`) is a
port of VIctory's `victory-formats` texture module (GPL-3.0), which follows AMD's addrlib (MIT,
notice kept in the file).
