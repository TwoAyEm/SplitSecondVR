# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

SplitSecondVR is a seated VR mod for the 32-bit Windows game Split/Second (Valve Index / SteamVR, or any OpenXR runtime). It is a **`d3d9.dll` proxy** dropped next to `SplitSecond.exe`: it hooks Direct3D 9, draws the game's menus and races twice (once per eye) and hands the picture to the headset runtime. The repository folder is `SplitSecondVR\` *inside the game folder* (`..\SplitSecond.exe` is the game); the shipped files (`d3d9.dll`, `openvr_api.dll`, `openxr_loader.dll`, ini, README, licences, install scripts) live at the repository root, the source under `source\`.

`source\NOTES.md` is the knowledge base: every finding about the game (shader names, constants, camera structures, address-space limits, what was measured in the headset) with numbered sections (7a ... 7aa, 8). Read the section for the area you touch before changing it, and add a section/paragraph when you learn something. `README.md` is the user documentation (settings tables must match `config.cpp`).

## Build, check, release

Needs Python 3 on the PATH (the Zig compiler is installed with `pip install ziglang` the first time). Zig cross-compiles to `x86-windows-gnu` (32-bit); every `src\*.cpp` is compiled, so a new source file needs no build-file edit, a new Windows library needs `-l...` in `source\build.bat`.

```
source\build.bat nodeploy     # build source\d3d9.dll only
source\build.bat deploy       # also copy it to the game folder and SplitSecondVR\ (close the game first; the old dll is kept in previous_build\)
```

There is no test runner. Host checks are standalone programs built and run by one Python script each (run from `source\`); there are no unit tests of the hooks themselves:

```
python tools\upscale_check.py          # FSR upscaler on WARP (gradient, seam, step edge)
python tools\desktop_message_check.py  # "Playing in VR" picture + a real D3D9/D3D9Ex device
python tools\openxr_check.py [--system]  # OpenXR backend; --system starts SteamVR/the runtime
python tools\check_ini_defaults.py     # every active line of release\SplitSecondVR.ini must equal the default in config.cpp
python tools\make_release.py           # dist\SplitSecondVR-<version>.zip
python tools\check_release_zip.py ..\dist\SplitSecondVR-<version>.zip
```

A new ini key goes in `config.h` / `config.cpp` (defaults live there), in the README settings table and, if it is user-facing, in `source\release\SplitSecondVR.ini`; `check_ini_defaults.py` recognises the `ReadIni*` helper names, so a new helper needs adding to its regex. The version is `SSVR_VERSION` in `src\core.h`. `.github\workflows\build.yml` builds on Windows and checks the zip; a pushed tag `v<version>` publishes it.

## Trying it in the game

The game runs on this machine: `SplitSecondVR.ini` in the repository root is the *local* working ini (gitignored; the shipped one is `source\release\SplitSecondVR.ini`). `Log=1` writes `SplitSecondVR.log` (a `stats:` line per second with fps and `free VA`, plus the events of every module); `[VR] Headless=1` runs without a headset. Starting `SplitSecond.exe` directly makes it relaunch itself through Steam (a second process carries on). With the headset plugged in the game starts SteamVR itself. The user plays and reports from the headset; they revert commits made before they have tested, so **do not commit until they say so**, and back up/restore their ini and `Documents\Disney Interactive Studios\Split Second\config_ss.cfg` around tests.

## Architecture (the parts that need several files to understand)

- **Proxy and hooks** (`dllmain.cpp`, `d3d_hooks.cpp`, `device_hooks.cpp`, `display_modes.cpp`, `iat_hooks.cpp`, `window_spoof.cpp`): the proxy forwards `d3d9.dll` and patches IDirect3D9 / IDirect3DDevice9 vtables. `CreateDevice` is turned into a D3D9**Ex** device (needed to share textures with D3D11) and, under a headset, forced to a windowed COPY device (`desktop_view.cpp`). `window_spoof.cpp` patches user32 / dinput8 imports in all modules: the game is told its window has the size it asked for, `GetForegroundWindow` is spoofed and game controllers are acquired in the background while the headset runs, `SetCursorPos` is a no-op.
- **Stereo core** (`stereo.cpp`, `matrix.cpp`, `cull_hook.cpp`, `debugregs.cpp`): world draws are recognised by the vertex constant `TransViewProj` (VS c33) and issued once per eye with a remapped matrix; deferred lights, full-screen passes, floor reflection, vignette, lens flare and motion blur have per-eye variants; the 2D UI pass is redirected into a separate texture (the HUD panel). `cull_hook` widens/turns the game's camera with hardware breakpoints (debug registers) on game code addresses of the Steam build 385319 (the retail build has the same code but different shader hashes: match shaders by constant names or instruction hashes, not whole-shader hashes).
- **Picture hand-off** (`vr_runtime.cpp`, `openxr_runtime.cpp`, `upscale_d3d11.cpp`): the game thread copies the back buffer into a ring of 3 shared textures (`VrOnPresent`); a **compositor thread** owns the session (OpenVR `VrThread` or OpenXR `OpenXrLoop`, chosen by `[VR] Api`), publishes the head pose, resubmits the latest picture at the headset's rate (with the pose it was rendered for, so the runtime reprojects) and shows the HUD / virtual screen as overlays (OpenVR) or quad layers (OpenXR). Optional FSR 1.0 upscale runs on that thread's D3D11 device before submit. OpenXR keeps its own recentre reference because the runtime cannot recentre for the app.
- **Frame rate** (`fps_mode.cpp`): `[Render] Use60Fps` patches the game's fixed 30/60 Hz simulation at run time; `fps_counter.cpp` draws the in-headset gauge.
- `probe.cpp`, `perf.cpp`, `watchdog.cpp` are research/diagnostic tools (frame captures on Num8/Num9, timing on Num7, freeze watchdog).

## Constraints that bite

- The game is **32-bit and not large-address-aware** (2 GB of address space): every render target grows with the resolution, free VA was 400-600 MB in a race at 3840x2160. Watch `free VA` in the log when adding textures.
- **Never patch the kernel32 `CreateFile*` imports of `SplitSecond.exe`** itself (SecuROM crashes the game); user32/LoadLibrary/binkw32 patches are fine. Direct reads of game memory crashed the game: use `ReadProcessMemory`.
- Debug registers must be armed from the Present hook (not from an exception handler); a game thread, not the compositor thread, owns the D3D9 device.
- `third_party\` holds the OpenVR and OpenXR headers; `LICENSE_*.txt` files are packaged with the release (add to both `make_release.py` and `check_release_zip.py` when adding one).
