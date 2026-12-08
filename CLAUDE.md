# racers-portable — agent notes

Cross-platform port (SDL3) of the [LEGO Racers decompilation](https://github.com/isledecomp/racers), modeled on [isle-portable](https://github.com/isledecomp/isle-portable). Windows/Linux/macOS today; emscripten deferred.

## Ground rules

- **The decompilation is the source of truth.** `LEGORacers/`, `GolDP/`, `common/` and `util/` come from the upstream decomp (git remote `racers`) and must stay mergeable: keep reccmp annotations (`// FUNCTION:`, `// GLOBAL:`, …) intact and do not rename or reorganize decomp code here.
- **Upstream-first policy.** Any change the original 32-bit binary could still byte-match (type modeling, renames, restructuring) is made in the decomp repo first — verified there with a full reccmp report diff — and arrives here by merge/rebase. Only genuine portability work is made directly in this repo.
- **Keep the touched-file surface tiny.** Rewritten app boundary: `LEGORacers/src/app/main.cpp`, `win32golapp.cpp`, `LEGORacers/src/video/` (player, AVI demuxer). Everything else in decomp directories should compile unmodified against the `miniwin/` headers; pointer-width fixes are a few lines each and tagged `// 64-bit compatibility:`. Platform hooks in decomp-adjacent code are tagged `// [library:xxx]` (window, filesystem, synchronization, input, audio, 2d, 3d, video, config).
- All platform work lives in `miniwin/` (DirectDraw/D3D6-IM, DirectSound, DirectInput 5 and a small Win32 surface over SDL3 + miniaudio) and `3rdparty/` (vendored FFmpeg n4.4.4 Indeo 5 decoder behind a minimal shim; `Indeo5_Open/Decode/Close`).
- `clang-format` everything you touch (CI-enforced; the vendored FFmpeg sources under `3rdparty/ffmpeg-indeo5/` except the wrapper are exempt and must stay byte-unmodified).

## Vita port documentation

`packaging/vita/sce_sys/` holds the LiveArea assets (`tools/vita/make_livearea.py` regenerates
them from the cover art). They reach the device only through a VPK install, and a reinstall over
an existing bubble keeps the app's old registration: when the LiveArea assets change in kind
(new files, not new pixels), delete the bubble and install fresh. `docs/vita-port/devlog/` holds dated development logs (symptom → cause → fix → lesson, with
numbers from the device). Add to them after every hardware milestone or hard-won fix; they are
written for other Vita porting projects. `tools/vita/` has the FTP deploy script and the crash
dump decoder; `tools/data/isextract.py` extracts the game data from the PC CD's InstallShield cab.

## Building

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

`DOWNLOAD_DEPENDENCIES=ON` (default) fetches SDL3 at a pinned release; with it OFF, a system SDL3 is found via `find_package`. A game installation (LEGO.JAM, `*.TUN`, Indeo 5 `*.AVI`) is required to run: `./build/LEGORacers --path <gamedir>`.

## Testing aids (environment variables)

- `RACERS_AUTOKEY="ms:scancode[:holdMs],..."` — scripted key injection (SDL scancodes; Alt/Ctrl/Shift chord state is tracked).
- `RACERS_TOUCH=0` — ignore the touchscreen entirely (the Vita defaults to off; `RACERS_TOUCH=1` in env.txt opts it in there).
- `RACERS_TOUCH=1` — mouse-as-finger testing: SDL mouse→touch synthesis feeds the touch layer so drag-steering/buttons/taps work without a touchscreen (touch-synthesized menu clicks are suppressed for these fingers to avoid doubling the real mouse).
- `RACERS_AUTOTOUCH="ms:d|m|u:nx:ny[:finger],..."` — scripted touch injection (normalized window coords; hold taps ≥50 ms so the per-frame edge polling sees them; `finger` defaults to 1, so a concurrent second finger needs an explicit `:2`).
- `RACERS_DUMP_EVERY=ms:prefix` / `RACERS_DUMP_FRAME=N:path` — periodic / single-frame screenshots.
- `RACERS_WATCHDOG=<ms>` — reports game-thread stalls with the miniwin phase they occurred in; slow operations (>30 ms) log themselves.
- `RACERS_GL_STATS=1` — per-100-frame draw stats and frame-time min/avg/max (run with `SDL_LOGGING="*=info"`).
- `RACERS_VSYNC=1`, `RACERS_WINDOW_TITLE=...` — vsync A/B lever; distinct window title for scripted test instances.
- `RACERS_GXM_MSAA=0|2|4` — Vita only: scene anti-aliasing level (default 4). On the Vita, variables are read from `ux0:data/racers/env.txt` (`KEY=VALUE` per line).
- `RACERS_VITA_CLOCKS=cpu,bus,gpu[,xbar]` — Vita only: clocks in MHz at start (stock 333,222,111), for measuring lower settings.
- `RACERS_SKIP_MOVIES=lmicmp.avi,...` — skip the named intro movies outright, without a frame shown. On the Vita every movie, the LEGO logo included, can also be skipped in-game with any key, click, gamepad button or tap (the player ignores the game's "not abortable" flag there).

## Player-facing options

`--path <dir>`, `--language <index>`, `--scale letterbox|stretch`, `--resolution native|original`, plus the original arguments (`-window`, `-novideo`, …). No `-window` means fullscreen. Alt+Enter toggles fullscreen.

Wide display modes (`-horzres 960 -vertres 544` on the Vita): the race scales itself, but menus, loading screens and 2D cinematics are fixed 640x480 layouts. The backend presents only that 640x480 corner, scaled, while the game is outside a race (`MiniwinSet2DCanvas`/`MiniwinGet2DCanvas` in `miniwinapp.h`; GXM backend only so far). Game-side hooks are tagged `// [library:2d]` (racesession.cpp, loadingscreen.cpp, menuinputdispatcher.cpp).

Vita defaults (main.cpp, overridable through `RACERS_ARGS`): `-horzres 960 -vertres 544`, `--scale stretch`, touch layer off. Buttons: the joystick button order reported to the game is the default binding order (`g_joystickButtons` in `miniwin/src/dinput/dinput.cpp`); on the Vita that is Cross accelerate, Square brake, L power-up, Triangle camera, Select HUD, R power slide, Circle look back, and Start is turned into Escape (pause) in `win32golapp.cpp`. In the menus the Vita maps Cross alone to "select", Circle to event 0xc (the back arrow's activation key, set in `MenuGameScreen::CreateTextButton`; 7, 9, 0xa and 0xb are previous/next in the selector widgets and 6/8 are the dispatcher's focus keys, so the back event must be none of those), Square to 5 (backspace in name entry) and L/R to 7/9 (previous/next letter); see `MenuInputHandler::MapAllJoystickButtons`. The driver's license name field always uses the original's joystick editing on the Vita (`driverlicensescreen.cpp`).

Touch (touchscreens/web): always-on additive controls — left-half drag steers (thumb held = throttle), drawn buttons for power-up/slide/brake + pause/look-back, tap-to-click menus, pause-dialog ▲✓▼ cluster, OSK name entry. Single local player only: Versus split-screen sessions stand the whole layer down (no overlay, fingers ignored; menus unaffected). Layer lives in `miniwin/src/dinput/touch.cpp` + `miniwin/src/d3d/backends/overlay.cpp`; game-side hooks are tagged `// [library:input]` (playercontrols.cpp, racesession.cpp, menutextfield.cpp, driverlicensescreen.cpp).
