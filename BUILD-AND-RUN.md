# Build and first run — step by step

Takes about 30–60 minutes the first time (mostly installing Visual Studio).
**Expected outcome of the first run:** the game starts, gets through early startup, and stops with a
Lockhart message naming the next Xbox piece to implement (most likely audio, graphics or storage).
That is success at this stage — it means everything before it worked. Send back `lockhart.log`.

---

## 1–2. Install everything (once) — automatic

Download the repo (or just `prereqs.bat` + `prereqs.ps1`) and **double-click `prereqs.bat`**.
It asks for administrator rights, checks each item below, and installs whatever is missing:

- Visual Studio 2022 Community with "Desktop development with C++" (includes CMake) — several GB
- Git for Windows
- Visual C++ 2015–2022 Redistributable (x64), updated to the latest
- Microsoft GameInput
- Gaming Services and the Xbox app (Microsoft Store) — provides `xgameruntime.dll`
- It also checks your Windows version and offers to set the page file to "System managed"

It's safe to run again any time. At the end it prints a summary; anything marked PROBLEM has a
note saying how to fix it by hand. **Restart the PC if it installed anything**, then open the Xbox
app once and sign in.

<details><summary>Doing it by hand instead</summary>

1. Visual Studio 2022 Community — https://visualstudio.microsoft.com/vs/community/ — tick
   **"Desktop development with C++"**.
2. Git — https://git-scm.com/download/win
3. In **Terminal (Admin)**: `winget install Microsoft.GameInput` and
   `winget install Microsoft.VCRedist.2015+.x64`
4. Install the **Xbox app** from the Microsoft Store and sign in once (installs Gaming Services).
5. Page file on "System managed" (System Properties → Advanced → Performance → Virtual memory).
</details>

## 3. Get and build Lockhart

Open **"x64 Native Tools Command Prompt for VS 2022"** (Start menu), then:

```bat
cd %USERPROFILE%
git clone https://github.com/MacAttack1/Lockhart-Nvidia.git
cd Lockhart-Nvidia
cmake -S . -B build -A x64
cmake --build build --config Release
```

The result is in `build\out\`: `lockhart.exe` and a `shims\` folder with 13 DLLs.

**If the build fails:** copy the first ~30 lines that contain `error` and send them. Don't try to fix
them by hand — they'll be quick for me to fix from the exact messages.

## 4. Self-test (no game needed)

```bat
build\out\lockhart.exe selftest
```

Every line should say **PASS**. This checks the memory emulation (the trickiest part) on your actual
Windows. If anything says FAIL, stop here and send the output plus `build\out\lockhart.log`.

## 5. Prepare a copy of the game

Copy your dump to a new folder, e.g. `D:\Game_Lockhart`. **Never work on the original.**
The folder must contain `game_scarlett_master.exe`.

```bat
build\out\lockhart.exe install D:\Game_Lockhart
build\out\lockhart.exe check D:\Game_Lockhart
```

`install` moves any original Xbox DLLs in the copy into `_xbox_originals\` and puts Lockhart's in.
`check` lists anything Windows or Lockhart can't provide. Save its output — send it either way.

- **"PROBLEM Gaming Runtime"** → step 2 (Xbox app) wasn't completed.
- **"PROBLEM GameInput"** → run `winget install Microsoft.GameInput` as admin.
- **MISSING functions in MSVCP140/VCRUNTIME140** → run the VC++ redistributable install from step 2.
- **MISSING api-ms-win-… / ext-ms-win-…** → note it; that's a Windows API set I'll provide a fallback for.

## 6. First run

```bat
build\out\lockhart.exe run D:\Game_Lockhart
```

Wait until it exits (a Lockhart message box or a crash). Then send:

1. the text printed in the console
2. `D:\Game_Lockhart\lockhart.log`
3. `D:\Game_Lockhart\lockhart_crash.dmp` **only if** it exists and I ask for it (it can be large)

### Optional second run — see further ahead

```bat
build\out\lockhart.exe run D:\Game_Lockhart --continue
```

Unimplemented functions then return 0 instead of stopping. The game will crash soon after, but the
log shows every Xbox function it touched on the way, which saves several rounds of back-and-forth.
Send that log too (rename the first one first, e.g. `lockhart-run1.log`, because each run replaces it).

## Reading the log yourself

- `UNIMPLEMENTED dll!Function called from game+0x…` — the next function to write.
- `PROBE Interface method #N` — the game used a method of an Xbox interface we only stand in for.
- `EXCEPTION ACCESS_VIOLATION at game+0x…` — a crash; the stack lines under it show how it got there.
- `EXCEPTION … BREAKPOINT … game+0x2215f…` — the game ran out of memory (its own out-of-memory
  assert). Close other programs and check the page file setting.
- `xgameruntime: InitializeApiImpl… FAILED` — the PC Gaming Runtime refused the game; send the log.

## Translated shaders (VIctory as an offline converter)

The game ships only AMD RDNA2 shader code, so Lockhart uses shaders translated ahead of time by
VIctory's translator (the `lockhart-export` branch of MacAttack1/VIctory-NVIDIA):

1. Download `victory.exe` from that branch's **Build victory.exe** GitHub Actions run (artifact
   `victory-exe`). No Rust install needed.
2. Run it once on the laptop that will play (the card decides the form of some programs):
   `victory.exe lockhart-export "<your dump folder>" --out "<your dump folder>\_lockhart\translated"`
   It writes one `<digest>.vsh` per shader plus `manifest.txt`. Re-run after updating victory.exe.
3. The console's rectangle draws need one more shader stage, which Lockhart compiles itself at
   run time with Microsoft's shader compiler. The build copies `dxcompiler.dll` and `dxil.dll`
   from the Windows SDK (installed with Visual Studio's C++ workload) and `lockhart install`
   puts them in the game folder; nothing to do by hand.
4. Lockhart loads the translations at pipeline creation (`LH_SHADERS=<folder>` overrides the location).
   `lockhart.log` says how many pipelines were created from translations.
