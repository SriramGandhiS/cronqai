# Cronq (Windows & Linux Always-on-Top AI Overlay)

Cronq (`v1.4.1`) is a lightweight, hardware-accelerated, non-focus-stealing desktop overlay built with native Win32 C++ (`cronqw.exe` / `cronq.exe`), Microsoft Edge **WebView2**, DirectComposition / **DWM glass**, and system-wide low-level keyboard/mouse hooks. It keeps AI web apps (ChatGPT, Claude, Gemini), a built-in browser, offline Local AI (`llama-server`), **CRONQ Live** transcription/assistance, **Snap** capture, and **Ghost Typer** floating above other windows without stealing focus or appearing in screen captures.

- **Quick Installation & Build Options (CMD / Git / PowerShell / Portable):** See **[INSTALL.md](./INSTALL.md)**.
- **Transparent / Unclickable Bug Fix:** Documented in full below ([Root Cause & Permanent Fix](#transparent--unclickable-overlay-bug--root-cause--permanent-fix)).

---

## Table of Contents

1. [How Cronq Works (Architecture)](#how-cronq-works-architecture)
2. [UI Elements & Interactive Controls](#ui-elements--interactive-controls)
3. [Hotkeys, Mouse Macros & CLI Commands](#hotkeys-mouse-macros--cli-commands)
4. [Appearance Modes & Capture Protection](#appearance-modes--capture-protection)
5. [Transparent / Unclickable Overlay Bug — Root Cause & Permanent Fix](#transparent--unclickable-overlay-bug--root-cause--permanent-fix)
6. [Configuration (`config.ini`) & Cross-Platform Parity](#configuration-configini--cross-platform-parity)
7. [Developer & AI Agent Playbook (How to Modify & Fix Bugs)](#developer--ai-agent-playbook-how-to-modify--fix-bugs)
8. [Testing & Verification](#testing--verification)

---

## How Cronq Works (Architecture)

On Windows, Cronq splits into a console IPC client (`cronq.exe`, compiled with `CRONQ_CONSOLE`) and a GUI daemon/supervisor (`cronqw.exe`).

```text
cronqw.exe (--supervise / --daemon)
 ├── Win32 Shell (overlay.cpp)        ── Topmost, WS_EX_NOACTIVATE, DWM/Layered alpha,
 │                                       WDA_EXCLUDEFROMCAPTURE, toast & drag/resize
 ├── WebView2 Host (browser.cpp)      ── 6 isolated WebView2 views:
 │                                       UI shell (kUi), Browser, ChatGPT, Claude, Gemini, Popup
 ├── UI Bridge (ui_bridge.cpp)        ── WebMessage JSON <-> C++ actions & WinHTTP Local AI proxy
 ├── Hook Thread (hotkey.cpp)         ── WH_KEYBOARD_LL + WH_MOUSE_LL global hotkeys & input gating
 ├── Focus & Z-Order Guard            ── focus_guard.cpp + raise.cpp (restores external focus,
 │                                       keeps overlay topmost above normal windows)
 ├── Input / Typing Engines           ── input.cpp + ghost.cpp (4 engines) + god_copy.cpp + killswitch.cpp
 ├── Capture & Live Assistants        ── snap.cpp / wgc_capture.cpp + live_{audio,stt,llm,session}.cpp
 └── Config & IPC (config.cpp/ipc.cpp)── %APPDATA%\cronq\config.ini + Named Pipe CLI commands
```

### Key Windows Source Modules (`windows/src/`)

| File(s) | Responsibility |
| :--- | :--- |
| `main.cpp` | CLI argument parsing, named-pipe `Remote()` forwarding, `--daemon`, `--supervise`, `--purge`, and auto-launching local `llama-server` (`127.0.0.1:9931`, model `Qwen2.5-3B-Instruct-Q4_K_M.gguf`). |
| `overlay.cpp` / `overlay.h` | Creates `CronqOverlayWindow` (`360x640` default, min `260x180`, compact `280` height, `24px` rounded corners). Handles `ApplyAlpha()`, `Paint()`, `UpdateRegion()`, `SetGhost()`, `SetCaptureHidden()`, `SetOpacity()` (`0.20..1.00`), `DockBottom()`, `SetFullscreen()`, and `UniversalReset()`. |
| `browser.cpp` / `browser.h` / `browser_logic.cpp` | Manages 6 WebView2 instances (`kUi=0`, `kBrowser=1`, `kChat=2`, `kClaude=3`, `kGemini=4`, `kPopup=5`), custom `ViewHostProc`, `RefreshAppearance()`, CDP key/paste dispatch, URL normalization, and `chatgptAllowlist`. |
| `ui_bridge.cpp` | Handles WebView2 JSON messages (`ready`, `appearance`, `slot`, `localai-query` -> `127.0.0.1:9931/v1/chat/completions`, `nav`, `back`, `live-*`, `launch-cicadalive`, `reset`, `snap`, `ghost-*`, `focus`, `url`, `window`, `pill`, `drag`, `dblclick-handle`, `popup-close`). |
| `hotkey.cpp` / `hotkey.h` | Dedicated thread with `WH_KEYBOARD_LL` & `WH_MOUSE_LL`. Maps configurable hotkeys, avoids menu-bar flash (`InjectAltSuppressor()`), handles `Alt+K`/`Alt+K+X` lock and `Alt+Shift+K` kill switch. |
| `theme.cpp` / `theme.h` / `theme_logic.cpp` | Manages appearance modes (`0..3`), `Cycle()`, `ToggleTone()`, and injected CSS/JS (`chatgpt_script.inc`) for ChatGPT minimal framing. |
| `focus_guard.cpp` & `raise.cpp` | Restores foreground focus to external apps when WebView2 receives activation, and runs a WinEvent + `100ms` restack loop (skipping taskbar, XAML hosts, and click-through layered windows). |
| `ghost.cpp` / `ghost_logic.cpp` | **Ghost Typer**: Countdown, focus-loss abort polling (`16ms`), and 4 typing/paste insertion engines (`0` GhostWriter, `1` ForcePasteInstant, `2` ForcePasteHuman, `3` GodPaste). |
| `god_copy.cpp` / `god_copy_worker.cpp` | Isolated selection read & paste (`Ctrl+Alt+C` / `Ctrl+Alt+V`) without trashing standard clipboard workflows. |
| `snap.cpp` / `screen_capture.cpp` / `wgc_capture.cpp` | Screenshot capture (`Alt+P` / `Alt+O` / `Alt+Shift+O`) temporarily restoring capture visibility so the overlay never captures itself cleanly into PNG clipboard output. |
| `live_audio.cpp`, `live_stt.cpp`, `live_llm.cpp`, `live_session.cpp` | **CRONQ Live**: Audio capture -> Deepgram STT -> Gemini / Groq / LocalAI LLM streaming responses and live transcript history. |
| `config.cpp` / `config.h` / `ini_writer.cpp` | Loads/saves `%APPDATA%\cronq\config.ini`, persists `mode`, corner, URLs, hotkeys, and maintains strict key parity with Linux `src/config.c`. |
| `app.cpp` / `ipc.cpp` | Named pipe server handling `STATUS`, `SHOW`, `HIDE`, `TOGGLE`, `MODE`, `GHOST`, `APP`, `LOAD`, `UNIVERSAL_RESET`, `KILL`, etc. |

---

## UI Elements & Interactive Controls

All UI views live in `windows/ui/index.html`, `windows/ui/cronq.css`, and `windows/ui/cronq.js`:

### 1. Header Status Bar (`.status-bar`)
- **`#appearance`**: Cycles appearance mode (`0 -> 1 -> 2 -> 3 -> 0`: Solid Dark -> Solid Light -> Camo Light -> Camo Dark).
- **`#mode` (`data-pill="mode"`)**: Toggles keyboard routing between **Mirror** (types in external app) and **Exclusive** (routes typing into overlay).
- **`#ghost-pill` (`data-pill="ghost"`)**: Toggles click-through **Solid** vs **Ghost** (`WS_EX_TRANSPARENT`).
- **`#grab`**: Alert/grab status indicator dot.
- **`#handle`**: Drag bar to move overlay; double-click toggles compact vs full height.
- **`[data-window="fullscreen"]`**: Toggles fullscreen overlay mode.
- **`[data-window="hide"]`**: Closes/hides the overlay without killing background hotkeys.

### 2. Home Launcher (`#home`)
- **`#home-search`**: Quick address/search bar inside the home view.
- **App Grid (`.apps`)**:
  - `[data-app="chatgpt"]` -> ChatGPT web view
  - `[data-app="claude"]` -> Claude web view
  - `[data-app="gemini"]` -> Gemini web view
  - `[data-app="localai"]` -> Local AI offline chat (`127.0.0.1:9931`)
  - `[data-app="browser"]` -> Embedded WebView2 browser
  - `[data-app="ghost"]` -> Ghost Typer view
  - `[data-app="live"]` -> CRONQ Live view (when enabled)
- **`#btn-cicadalive`**: Launches CicadaLive integration when installed alongside Cronq.

### 3. Content Panes & Modals
- **Browser (`#browser`)**: `#url-form`, `#url`, `#reload`, `#progress`, `.content-slot`.
- **AI Web Views**: `#chatgpt`, `#claude`, `#gemini` plus `#popup` (`#popup-close`, `#popup-slot`) for OAuth/popup windows.
- **Local AI (`#localai`)**: `#local-messages`, `#local-input`, `#local-send`.
- **CRONQ Live (`#live`)**: `#live-start`, `#live-pause`, `#live-stop`, `#live-answer-now`, `#live-keys-btn`, `#live-keys-panel` (`#live-dg-key`, `#live-gm-key`, `#live-keys-save`), `#live-transcript-list`, `#live-interim`, `#live-clear`, `#live-prev`, `#live-next`, `#live-copy-ans`, `#live-clear-ans`, `#live-err-btn`, `#live-answer-view`, `#live-input`, `#live-send`.
- **Ghost Typer (`#ghost`)**: `#editor`, `#count`, `.engine-btn` (`data-engine` `0..3`), `#human` toggle, `#safe` focus-safety toggle, `[data-speed]` (`0..2`), `#ghost-status`, `#eta`, `#start`.

### 4. Toast, Resize Frame & Bottom Navigation
- **`#toast`**: Status notification bar (mode, opacity, reset, snap, ghost status).
- **Resize handles**: `.resize-edge`, `.resize-grip`, `.resize-corner` (`data-edges`) around the window perimeter.
- **Bottom Nav (`.bottom-nav`)**:
  - **`#back`**: Browser/app history back
  - **`[data-app="home"]`**: Return to Home grid
  - **`[data-action="reset"]`**: **Universal Reset** (Home + Mirror + Solid + Mode `0` Dark)
  - **`#typer`**: Toggle/launch Ghost Typer
  - **`#snap`**: Capture screenshot to clipboard (`#snap` button / `Alt+P`)

---

## Hotkeys, Mouse Macros & CLI Commands

### Default Global Hotkeys & Mouse Buttons

| Input | Action | Notes |
| :--- | :--- | :--- |
| `Alt+C` / `Shift+C` / `Mouse XButton2` | Show / Hide overlay (`Toggle`) | `toggle_key` defaults to `c` in `config.ini` |
| `Alt+Shift+C` or `Alt+X` | Cycle Appearance / Camouflage | `hotkey.cpp` auto-routes `Alt+X` & `Alt+Shift+C` when `toggle_key = c` |
| `Alt+T` | Toggle Light / Dark tone (`Tone`) | Preserves transparency/solid state |
| `Alt+G` | Toggle Ghost click-through (`Ghost`) | Makes overlay non-clickable until pressed again or `--ghost off` |
| `Alt+A` / `Alt+S` | Decrease / Increase opacity | Clamped between `0.20` and `1.00` |
| `Alt+F` / `Alt+D` | Toggle Fullscreen / Default Size | Resizes overlay window |
| `Alt+Left` / `Alt+Right` | Dock bottom-left / bottom-right | Saves corner to `config.ini` |
| `Alt+M` | Toggle Mirror / Exclusive mode | Controls keystroke routing |
| `Alt+W` / `Mouse XButton1` | Start Ghost Typer (`GhostWrite`) | Types `#editor` text into target window |
| `Alt+P` | Snap screenshot to clipboard | Temporarily unhides capture, copies PNG |
| `Alt+O` / `Alt+Shift+O` | Experimental WGC full / window snap | Windows 10/11 WGC path |
| `Ctrl+Alt+C` / `Ctrl+Alt+V` | God Copy / God Paste | Isolated worker copy/paste |
| `Alt+K` -> `Alt+K+X` | Lock / Unlock chord | Hides overlay & blocks other hotkeys until `Alt+K+X` |
| `Alt+Shift+K` | Kill switch prompt | Press `Enter` to quit/purge or `Esc` to cancel |

### CLI Reference (`cronq.exe`)

```cmd
cronq status                 :: Print live daemon state (VISIBLE, APP, APPEARANCE, MODE, GHOST, LOCKED, ...)
cronq show / cronq hide      :: Show or hide the overlay window
cronq reset                  :: Universal Reset (Home + Mirror + Solid + Appearance Mode 0)
cronq --ghost on|off         :: Enable or disable click-through Ghost mode
cronq --mode mirror|exclusive:: Set keyboard mode
cronq --app <name>           :: Switch view: home, chatgpt, claude, gemini, localai, browser
cronq --load <url>           :: Open URL inside browser view
cronq --opacity <0.2..1.0>   :: Set overlay opacity
cronq --size <w> <h>         :: Resize overlay
cronq --get-geometry         :: Print current X Y W H geometry
cronq --fullscreen           :: Toggle fullscreen
cronq --default-size         :: Reset size to default
cronq --reload-config        :: Reload %APPDATA%\cronq\config.ini cleanly
cronq kill                   :: Stop running daemon cleanly
cronq --version              :: Print version (1.4.1)
```

---

## Appearance Modes & Capture Protection

| Mode (`[appearance] mode`) | Name | Rendering Path | Clickable? |
| :--- | :--- | :--- | :--- |
| `0` | Solid Dark *(default)* | `WS_EX_LAYERED` + `LWA_ALPHA` (`#0c0c0e` background) | Yes (unless `Ghost` is on) |
| `1` | Solid Light | `WS_EX_LAYERED` + `LWA_ALPHA` (`#f4f4f5` background) | Yes (unless `Ghost` is on) |
| `2` | Camouflage Light (black text) | DWM `DwmExtendFrameIntoClientArea(-1)` + WebView2 `{0,0,0,0}` | **Yes** (`Ghost` off) / **No** (`Ghost` on) |
| `3` | Camouflage Dark (white text) | DWM `DwmExtendFrameIntoClientArea(-1)` + WebView2 `{0,0,0,0}` | **Yes** (`Ghost` off) / **No** (`Ghost` on) |

Capture hiding uses `SetWindowDisplayAffinity(..., WDA_EXCLUDEFROMCAPTURE)` (`hide_from_capture = true` by default in `[appearance]`).

---

## Transparent / Unclickable Overlay Bug — Root Cause & Permanent Fix

Previously, entering transparent/camouflage mode (`mode = 2`) could trap users with an unclickable, control-less overlay that persisted across restarts.

### Why It Happened (Root Causes)
1. **Win32 `LWA_COLORKEY` hit-test exclusion (`windows/src/overlay.cpp`):** `ApplyAlpha()` combined `WS_EX_LAYERED` with `LWA_ALPHA | LWA_COLORKEY`. On Windows, every pixel matching `LWA_COLORKEY` is skipped by hit-testing (`WindowFromPoint` falls straight through to desktop/apps underneath), making empty/transparent regions unclickable even when Ghost mode was **off**.
2. **Hidden UI bars under CSS (`windows/ui/cronq.css`):** `:root[data-appearance="2"]` previously applied `display:none!important` to `.status-bar` (which holds `#appearance`, `#mode`, `#ghost-pill`, `#handle`, fullscreen, close) and `.bottom-nav`, hiding every button needed to change views or exit transparency.
3. **Camouflage hotkey collision (`windows/src/hotkey.cpp`):** When default `toggle_key` changed to `'c'` and `Shift+C` was added for toggle, `Match('C')` matched `Id::Toggle` first, leaving `Id::Camouflage` unreachable via `Alt+C`.
4. **Sticky state in `config.ini`:** Clicking `#appearance` persisted `mode = 2` to `%APPDATA%\cronq\config.ini`, so relaunching restored the trapped window immediately.

### How It Is Permanently Fixed
1. **DWM Glass (`DwmExtendFrameIntoClientArea`) instead of `LWA_COLORKEY` for interactive camouflage (`windows/src/overlay.cpp`, `windows/src/browser.cpp`):**
   - When `camo && !ghost`, `ApplyAlpha()` clears `WS_EX_LAYERED` and enables `DwmExtendFrameIntoClientArea(g_hwnd, {-1,-1,-1,-1})` (logging any failed `HRESULT`). `Paint()` fills with `BLACK_BRUSH` (`0x00000000`) and WebView2 renders with transparent `COREWEBVIEW2_COLOR{0, 0, 0, 0}`. Result: transparent appearance with **100% clickable client area** (`25/25` `WindowFromPoint` hits verified).
   - `WS_EX_LAYERED` + `LWA_COLORKEY` + `WS_EX_TRANSPARENT` is now used **only** when Ghost mode (`ghost == true`, toggled by `Alt+G`, `#ghost-pill`, or `--ghost on`) is explicitly enabled.
2. **Always-visible controls in transparent modes (`windows/ui/cronq.css`, `windows/ui/cronq.js`):**
   - Removed `display:none!important` on `.status-bar` and `.bottom-nav` so all buttons, tabs, sliders, and window controls remain visible and interactive in both Camo Light (`2`) and Camo Dark (`3`) across Home, Browser, Ghost Typer, Local AI, and Live views.
   - `#appearance` cycles cleanly across all 4 modes (`% 4`) and adjusts root opacity cleanly when `appearance >= 2`.
3. **Reachable Camouflage hotkeys (`windows/src/hotkey.cpp`):**
   - `ToggleUsesC()` automatically routes `Alt+Shift+C` (`mods == 9 && vk == 'C'`) and `Alt+X` to `Id::Camouflage` whenever `toggle_key = c`, preserving `Alt+C` / `Shift+C` for Toggle.
4. **Reset safety escape (`windows/src/overlay.cpp`):**
   - `UniversalReset()` explicitly calls `theme::SetMode(0)` alongside Mirror mode and `GhostMode::Off`, ensuring `cronq reset` or clicking the bottom-nav Reset button always restores opaque Solid Dark mode.
5. **Automated regression guard in CTest (`windows/tests/transparent_click_guard.py`, `windows/tests/config_test.cpp`):**
   - Fails the test suite immediately if `appearanceMode` default ever drifts from `0`, if `overlay.cpp` drops DWM or applies `LWA_COLORKEY` when `!ghost`, if `UniversalReset()` stops resetting mode `0`, if `browser.cpp` loses `{0,0,0,0}`/`BLACK_BRUSH`, if `hotkey.cpp` drops the `toggle_key = c` camouflage binding, or if `cronq.css` hides `.status-bar`/`.bottom-nav` under `data-appearance="2"`.

---

## Configuration (`config.ini`) & Cross-Platform Parity

User settings live at:
- **Config file:** `%APPDATA%\cronq\config.ini`
- **Logs:** `%LOCALAPPDATA%\cronq\cronq.log`
- **Installed binaries & UI:** `%LOCALAPPDATA%\Programs\Cronq\`

> **Important Parity Rule for Contributors & AI Agents:**
> `windows/tests/config_key_parity.py` enforces exact equality between Linux defaults (`src/config.c`), Windows `kDefaultIni` (`windows/src/config.cpp`), and `shared/fixtures/config_defaults.ini`, as well as `chatgptAllowlist`. Whenever you add or edit default INI keys, update all three files together.

---

## Developer & AI Agent Playbook (How to Modify & Fix Bugs)

Anyone (human developer or automated coding agent) can inspect, edit, rebuild, and redeploy Cronq without guesswork using the map below.

### Quick Triage Commands
```cmd
cronq status                                  :: Inspect current VISIBLE, APP, APPEARANCE, MODE, GHOST state
cronq --ghost off && cronq reset              :: Emergency recover clickability & reset to Mode 0 Solid Dark
type "%LOCALAPPDATA%\cronq\cronq.log"         :: Inspect runtime Win32 / DWM / WebView2 / Hotkey logs
type "%APPDATA%\cronq\config.ini"             :: Inspect persisted mode, toggle_key, opacity, corner, URLs
```

### Where to Edit Specific Behaviors

| If you want to change... | Edit this file | Notes |
| :--- | :--- | :--- |
| UI buttons, layout, cards, text | `windows/ui/index.html`, `windows/ui/cronq.css`, `windows/ui/cronq.js` | Rebuild copies `windows/ui/` into `windows/build/ui/`; run `install.ps1` to copy to `%LOCALAPPDATA%\Programs\Cronq\ui\` |
| Window alpha, DWM glass, Ghost click-through, Reset, geometry | `windows/src/overlay.cpp` | Check `ApplyAlpha()`, `Paint()`, `SetGhost()`, `UniversalReset()` |
| WebView2 transparent fill, popups, ChatGPT/Claude/Gemini tabs | `windows/src/browser.cpp`, `windows/src/ui_bridge.cpp` | Check `ViewHostProc()`, `RefreshAppearance()`, `OnMessage()` |
| Global hotkeys or mouse buttons | `windows/src/hotkey.cpp`, `windows/src/hotkey.h` | Check `Match()`, `LowLevelKeyboardProc()`, `Dispatch()` |
| ChatGPT custom CSS or Light/Dark mode state | `windows/src/theme.cpp`, `windows/src/chatgpt_script.inc` | Theme modes `0..3` shared with `theme_logic.cpp` |
| Ghost Typer timing or insertion method | `windows/src/ghost.cpp`, `windows/src/ghost_logic.cpp` | Engines `0..3` |
| Focus restoration or Always-on-Top behavior | `windows/src/focus_guard.cpp`, `windows/src/raise.cpp` | Restack watchdog skips taskbar / XAML / click-through layered windows |
| Screenshot capture or WGC snap | `windows/src/snap.cpp`, `windows/src/screen_capture.cpp`, `windows/src/wgc_capture.cpp` | Temporarily switches `WDA_EXCLUDEFROMCAPTURE` |
| Default config keys | `windows/src/config.h`, `windows/src/config.cpp`, `src/config.c`, `shared/fixtures/config_defaults.ini` | Must keep `config_key_parity` passing |

### Rebuild, Test & Redeploy Loop

**Visual Studio Generator:**
```cmd
cmake --build windows\build --config Release -j
ctest --test-dir windows\build -C Release --output-on-failure
powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

**Ninja + MSVC Build Tools (`vcvars64.bat`):**
```cmd
cmd /c "\"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat\" && cmake --build windows\build && ctest --test-dir windows\build --output-on-failure"
powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

---

## Testing & Verification

Running `ctest --test-dir windows/build --output-on-failure` executes **23 unit, parity, and regression guard checks**:

- `config_key_parity` — enforces key & ChatGPT allowlist parity across C, C++, and shared fixture INI defaults
- `transparent_click_guard` — permanently guards DWM clickable camouflage, visible UI controls, `toggle_key=c` camouflage hotkey dispatch, transparent WebView2 fill, and `UniversalReset()` mode reset
- `config_parser`, `parity_config`, `ini_writer_test`
- `god_copy_protocol_test`, `capture_logic_test`, `browser_logic_test`, `jsonlite_test`, `log_rotate_test`
- `geometry_test`, `ghost_logic_test`, `snap_logic_test`, `key_translate_test`, `input_logic_test`, `lock_logic_test`
- `theme_logic_test`, `image_logic_test`, `image_codec_test`, `crash_report_test`, `recovery_logic_test`, `purge_logic_test`, `update_logic_test`

Additional live Win32/WebView2 runtime tests built alongside `cronqw.exe` in `windows/build/` and `windows/tests/`:
- `theme_runtime_test.exe` — live HWND `WS_EX_LAYERED` vs DWM hit-testing (`WindowFromPoint`) & 4-mode button/DOM assertions
- `camouflage_hotkey_runtime_test.ps1` — live `Alt+X` / `Alt+Shift+C` hotkey and `cronq.log` diagnostics check
- `browser_runtime_test.exe`, `capture_runtime_test.exe`, `god_copy_runtime_test.exe`, `runtime_test.exe`
