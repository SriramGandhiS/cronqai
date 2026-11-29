# Cronq Agent & Developer Field Guide (Lessons, Bug Fixes & Critical Files)

Concise single-file engineering reference for AI agents and contributors working on Cronq (`Windows` & `Linux`).

- Project showcase, architecture diagrams & controls: [README.md](./README.md)
- Quick installation commands: [INSTALL.md](./INSTALL.md)

---

## 1. Critical Files & Invariants (Do Not Break)

| Rule / File(s) | Why It Is Critical |
| :--- | :--- |
| `windows/src/config.h` + `windows/src/config.cpp` (`kDefaultIni`) + `src/config.c` + `shared/fixtures/config_defaults.ini` | `ctest` target `config_key_parity` asserts **exact equality** across Windows defaults, Linux defaults, shared fixtures, and `chatgptAllowlist`. Never modify default keys or `kDefaultIni` in only one file. Default `appearanceMode` MUST stay `0` (`config_test.cpp`). |
| `windows/src/overlay.cpp` (`ApplyAlpha`, `UniversalReset`) | Interactive camouflage (`mode >= 2`, `ghost == false`) MUST clear `WS_EX_LAYERED` and use `DwmExtendFrameIntoClientArea` (`BLACK_BRUSH`). `LWA_COLORKEY` is strictly for explicit Ghost mode (`ghost == true`). `UniversalReset()` MUST keep `theme::SetMode(0);`. Enforced by `transparent_click_guard.py`. |
| `windows/src/browser.cpp` (`ViewHostProc`, `RefreshAppearance`) | WebView2 child host windows MUST erase with `BLACK_BRUSH` and `COREWEBVIEW2_COLOR{0, 0, 0, 0}` in camouflage so DWM alpha composites cleanly without blocking mouse hit-tests. |
| `windows/src/hotkey.cpp` (`ToggleUsesC`, `Match`) | `toggle_key` defaults to `'c'` (`Alt+C` / `Shift+C`). Keep `ToggleUsesC()` routing `Alt+Shift+C` and `Alt+X` to `Id::Camouflage`, or transparent mode toggling breaks. |
| `windows/ui/cronq.css` & `windows/ui/cronq.js` | Under `:root[data-appearance="2"]`, `.status-bar` and `.bottom-nav` MUST stay visible and clickable (`display:none!important` on navigation/status bars traps users). No HTML `title="..."` attributes anywhere (native OS tooltip windows bypass `WDA_EXCLUDEFROMCAPTURE`). Strict CSP (`default-src 'self'; script-src 'self'; style-src 'self'`). |
| `%APPDATA%\cronq\config.ini` & user `~/.gemini` | Runtime user files only. Never commit secrets/API keys or edit user IDE/agent configs. |

---

## 2. Recurring Bugs — Lessons Learned & How to Fix Them

### Bug 1: Overlay Is Transparent & Unclickable (Click-Through Trap)
- **Symptoms:** User enters Camouflage/Transparent mode (`mode = 2` or `3`), empty areas pass clicks through to apps behind Cronq, top/bottom buttons disappear, `Alt+C` stops switching camouflage off, and restarting Cronq re-opens trapped because `mode = 2` was written to `%APPDATA%\cronq\config.ini`.
- **Root Causes Found:**
  1. `overlay.cpp` `ApplyAlpha()` previously used `WS_EX_LAYERED` + `LWA_COLORKEY`, causing Win32 to exclude background pixels from `WindowFromPoint` hit-testing.
  2. `windows/ui/cronq.css` set `display:none!important` on `.status-bar` and `.bottom-nav` in `:root[data-appearance="2"]`.
  3. `hotkey.cpp` matched `Alt+C` to `Id::Toggle` when `toggle_key = c`, shadowing `Id::Camouflage`.
- **Permanent Fix & Verification:**
  - `ApplyAlpha()` drops `WS_EX_LAYERED` and uses DWM glass when `camo && !ghost` (with `HRESULT` error logging).
  - `cronq.css` keeps `.status-bar` and `.bottom-nav` visible with glass styling; `cronq.js` cycles `#appearance` `% 4`.
  - `UniversalReset()` calls `theme::SetMode(0)`.
  - Guarded in CI/CTest by [`windows/tests/transparent_click_guard.py`](./windows/tests/transparent_click_guard.py) and `config_parser`.
- **Instant User Recovery:** `cronq --ghost off && cronq reset` (or set `mode = 0` in `%APPDATA%\cronq\config.ini`).

### Bug 2: Runtime WebView2 Tests Fail with `hr=0x800700AA` (`ERROR_BUSY`)
- **Why:** If desktop `cronqw.exe` is already running, it holds an exclusive lock on `%LOCALAPPDATA%\cronq\webview`.
- **Fix:** Stop the running daemon before running runtime executables (`theme_runtime_test.exe`, `browser_runtime_test.exe`):
  ```cmd
  "%LOCALAPPDATA%\Programs\Cronq\cronq.exe" kill
  windows\build\theme_runtime_test.exe
  ```

### Bug 3: Screen Pixel (`GetPixel`) / `SendInput` Failures in Automated Agent Shells
- **Why:** Non-interactive / restricted agent shells isolate desktop pixel reads (`GetPixel(GetDC(nullptr))` reads `0xFFFFFFFF`) and block UIPI synthetic input (`sendkeys.exe`). Processes started from a command runner may also terminate when that command ends.
- **How to Verify Reliably:**
  1. Start `cronqw.exe --daemon --show` and test in the **same** command block.
  2. Inspect IPC state via `cronq.exe status`.
  3. Test hit-testing using Win32 `WindowFromPoint` + `GetAncestor(hwnd, GA_ROOT)` (checking `rootHwnd == overlayHwnd`, because child WebView2 `Chrome_RenderWidgetHostHWND` belongs to `msedgewebview2.exe` while rooted in `CronqOverlayWindow`).

### Bug 4: Focus Stealing / Disappearing Above Fullscreen Apps
- **Where:** `windows/src/overlay.cpp` (`WS_EX_NOACTIVATE`, `MA_NOACTIVATE`), `windows/src/focus_guard.cpp`, `windows/src/raise.cpp`.
- **Lesson:** `raise.cpp` must continue skipping taskbar, XAML hosts, and `WS_EX_TRANSPARENT | WS_EX_LAYERED` windows to prevent Z-order fighting or desktop flicker.

### Bug 5: CRLF Line Endings & MSVC Ninja Build Environment
- **Lesson:** Files in `windows/` use CRLF (`\r\n`). Exact multi-line patchers should preserve CRLF cleanly. If `windows/build` uses Ninja instead of MSBuild, invoke `cmake --build windows/build` inside Visual Studio `vcvars64.bat`.

---

## 3. Where to Edit What (Quick Bug-Fix Map)

| Bug / Feature Area | Primary Files to Inspect & Edit | Key Tests |
| :--- | :--- | :--- |
| UI buttons, layout, theme CSS, WebMessage calls | `windows/ui/index.html`, `windows/ui/cronq.css`, `windows/ui/cronq.js` | `transparent_click_guard` |
| Window chrome, DWM glass, Ghost mode, Capture hiding, Reset | `windows/src/overlay.cpp`, `windows/src/overlay.h` | `transparent_click_guard`, `theme_runtime_test.exe`, `geometry_test` |
| Embedded AI views, popups, transparent canvas fill, URL routing | `windows/src/browser.cpp`, `windows/src/browser_logic.cpp`, `windows/src/ui_bridge.cpp` | `browser_logic_test`, `browser_runtime_test.exe` |
| Global hotkeys, `Alt` suppression, mouse `XBUTTON1/2`, Lock chord | `windows/src/hotkey.cpp`, `windows/src/hotkey.h`, `windows/src/lock_logic.cpp` | `key_translate_test`, `lock_logic_test`, `camouflage_hotkey_runtime_test.ps1` |
| Light/Dark/Camo palettes & ChatGPT minimal injection | `windows/src/theme.cpp`, `windows/src/theme_logic.cpp`, `windows/src/chatgpt_script.inc` | `theme_logic_test`, `theme_runtime_test.exe` |
| Ghost Typer insertion engines (`0..3`) & focus guard | `windows/src/ghost.cpp`, `windows/src/ghost_logic.cpp`, `windows/src/god_copy.cpp` | `ghost_logic_test`, `god_copy_protocol_test` |
| Local AI bridge (`127.0.0.1:9931`) & CRONQ Live streaming | `windows/src/main.cpp`, `windows/src/ui_bridge.cpp`, `windows/src/live_*.cpp` | Live IPC / log verification |
| Screenshots / WGC frame capture | `windows/src/snap.cpp`, `windows/src/screen_capture.cpp`, `windows/src/wgc_capture.cpp` | `snap_logic_test`, `capture_logic_test`, `image_codec_test` |
| Config parsing, INI round-trip & Linux/Windows parity | `windows/src/config.h`, `windows/src/config.cpp`, `src/config.c`, `shared/fixtures/config_defaults.ini` | `config_key_parity`, `config_parser`, `parity_config`, `ini_writer_test` |

---

## 4. Fast Verification & Redeploy Loop

**Ninja + Build Tools:**
```cmd
cmd /c "\"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat\" && cmake --build windows\build && ctest --test-dir windows\build --output-on-failure"
powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

**Visual Studio Generator (`-A x64`):**
```cmd
cmake --build windows\build --config Release -j
ctest --test-dir windows\build -C Release --output-on-failure
powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

**Runtime Triage Paths:**
- Logs: `%LOCALAPPDATA%\cronq\cronq.log`
- Config: `%APPDATA%\cronq\config.ini`
- Installed runtime: `%LOCALAPPDATA%\Programs\Cronq\` (`cronq.exe`, `cronqw.exe`, `WebView2Loader.dll`, `ui\`)
