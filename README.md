# Cronq AI: Non-Intrusive Desktop Overlay, Multi-Model AI Workspace & Text Dispatcher

[![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20%7C%20Linux%20X11-blue.svg)](https://github.com/SriramGandhiS/cronqai)
[![Architecture](https://img.shields.io/badge/Architecture-Win32%20%7C%20WebView2%20%7C%20DWM%20Glass-darkgreen.svg)](https://github.com/SriramGandhiS/cronqai)
[![Standard](https://img.shields.io/badge/C%2B%2B-17%20%2F%20C11-purple.svg)](https://github.com/SriramGandhiS/cronqai)
[![Tests](https://img.shields.io/badge/CTest-25%2F25%20Passing-success.svg)](#verification-suite)

Cronq AI (`v1.4.1`) is an ultra-low-overhead, non-activating desktop overlay (`cronqw.exe` / `cronq.exe`) that floats above editors, IDEs, browsers, and fullscreen apps without stealing keyboard focus or showing up in screen recordings.

- **Quick Installation (CMD, Git, PowerShell, Portable, Uninstall):** [INSTALL.md](./INSTALL.md)
- **AI Agent Lessons, Bug Fixes & Critical Parity Rules:** [AGENT.md](./AGENT.md)

---

## Screenshots

### Floating Non-Focus-Stealing Overlay (`screenshot.png`)
![Cronq floating over a fullscreen browser](assets/screenshot.png)

*Cronq anchored bottom-left on top of a fullscreen browser session while the page behind retains keyboard focus.*

### UI Workspace Views (Rendered from [`windows/ui/`](./windows/ui))

| Home 4-Column AI Launcher | Interactive Transparent Mode (Camo Dark) | Ghost Typer (4 Dispatch Engines) |
| :---: | :---: | :---: |
| ![Cronq 4-column home launcher](assets/ss-home.png) | ![Cronq transparent DWM glass over IDE code](assets/ss-transparent.png) | ![Cronq Ghost Typer multi-engine view](assets/ss-ghost.png) |
| Instant switching across ChatGPT, Claude, Gemini, Local AI (`127.0.0.1:9931`), Chrome, Ghost Typer, and CicadaLive. | **DWM Glass (`DwmExtendFrameIntoClientArea`):** stays transparent over code while every control remains visible and clickable. | Switch between Ghost Writer, ForcePaste Instant, ForcePaste Human, and God-Paste with cadence and focus safety toggles. |

---

## Architectural Overview

Cronq decouples interactive UI rendering from OS-level input capture, Z-order protection, and target typing dispatch.

### High-Level Architecture

```text
+----------------------------------------------------------------------------------+
|                                TARGET ENVIRONMENT                                |
|                         (Editor / IDE / Terminal / GUI)                          |
|                                                                                  |
|    +------------------------------------------------------------------------+    |
|    | Active Focused Buffer (Retains Focus via WS_EX_NOACTIVATE Overlay)     |    |
|    +------------------------------------^-----------------------------------+    |
+-----------------------------------------|----------------------------------------+
                                          |
                +-------------------------+--------------------------+
                |        Unified Low-Level Dispatch Subsystem        |
                +------------^-----------------^------------------^--+
                             |                 |                  |
              +--------------+---+     +-------+--------+     +---+--------------+
              |   Ghost Writer   |     |   ForcePaste   |     |     God-Paste    |
              |   (VK_PACKET)    |     | (Batch/Human)  |     |  (Worker IPC)    |
              +------------------+     +----------------+     +------------------+
                                               ^
                                               | Local UI Bridge + Named Pipe IPC
+----------------------------------------------+-----------------------------------+
|                            CRONQ OVERLAY SUBSYSTEM                               |
|  +---------------------------------------+   +--------------------------------+  |
|  | Native Win32 Core (C++17)             |   | WebView2 Multi-View Host       |  |
|  | * WH_KEYBOARD_LL & WH_MOUSE_LL Hooks  |<->| * kUi (Shell Controls & Home)  |  |
|  | * DWM Glass / Layered Alpha / Ghost   |   | * kBrowser / ChatGPT / Claude  |  |
|  | * WDA_EXCLUDEFROMCAPTURE + FocusGuard |   | * Gemini / Popup / Local AI    |  |
|  +---------------------------------------+   +--------------------------------+  |
+----------------------------------------------------------------------------------+
```

### End-to-End Subsystem Flow

```mermaid
flowchart LR
    CLI["cronq.exe (CLI Client)"] -->|"Named Pipe IPC"| App["app.cpp (Command Router)"]
    Hooks["hotkey.cpp (WH_KEYBOARD_LL & WH_MOUSE_LL)"] -->|"Hotkeys & Locks"| App
    App --> Shell["overlay.cpp (CronqOverlayWindow HWND)"]
    Shell -->|"DWM / Alpha / Ghost"| WebHost["browser.cpp (6 WebView2 Views)"]
    WebHost <-->|"WebMessage JSON"| Bridge["ui_bridge.cpp"]
    Bridge -->|"WinHTTP POST"| LocalLLM["llama-server (127.0.0.1:9931)"]
    Bridge --> Live["CRONQ Live (live_audio -> live_stt -> live_llm)"]
    Bridge --> Ghost["ghost.cpp (4 Insertion Engines)"]
    Bridge --> Snap["snap.cpp / wgc_capture.cpp (Clean Capture)"]
    Guard["focus_guard.cpp + raise.cpp"] -->|"Restore External Focus & Topmost"| Shell
    Cfg["config.cpp (%APPDATA%\\cronq\\config.ini)"] <-->|"Load / Persist"| App
```

### DWM Glass vs. Ghost Mode Window Rendering

To ensure transparent appearance never traps the cursor as non-clickable unless explicitly requested, `overlay.cpp` (`ApplyAlpha`) and `browser.cpp` (`ViewHostProc`, `RefreshAppearance`) separate **interactive transparency** from **Ghost click-through**:

```mermaid
flowchart TD
    Mode["Appearance Mode Check (overlay.cpp ApplyAlpha)"] --> IsCamo{"Camouflage Mode >= 2?"}
    IsCamo -->|"No (Mode 0 Dark / 1 Light)"| Layered["WS_EX_LAYERED + LWA_ALPHA (Opaque Background)"]
    IsCamo -->|"Yes (Mode 2 Camo Light / 3 Camo Dark)"| IsGhost{"Ghost Mode On?"}
    IsGhost -->|"No (Clickable)"| DwmGlass["Clear WS_EX_LAYERED -> DwmExtendFrameIntoClientArea(-1) + BLACK_BRUSH + WebView2 {0,0,0,0}"]
    IsGhost -->|"Yes (Click-Through)"| ClickThrough["WS_EX_LAYERED + LWA_ALPHA + LWA_COLORKEY + WS_EX_TRANSPARENT"]
    DwmGlass -->|"WindowFromPoint"| HitYes["Clickable Client Area & Visible Bars (25/25 Hits)"]
    ClickThrough -->|"WindowFromPoint"| HitNo["Clicks Pass Through to Underlying App (0/25 Hits)"]
    Reset["UniversalReset (cronq reset / Reset Button)"] -->|"theme::SetMode(0) + Ghost Off + Mirror + Home"| Layered
```

### Unified Multi-Engine Text Insertion Pipeline

```mermaid
flowchart TD
    Buffer["Ghost Typer Editor Buffer"] --> EngineRouter{"Engine Selector"}

    EngineRouter -->|"Engine 0"| GW["Ghost Writer Engine"]
    EngineRouter -->|"Engine 1"| FPI["ForcePaste Instant Engine"]
    EngineRouter -->|"Engine 2"| FPH["ForcePaste Human Engine"]
    EngineRouter -->|"Engine 3"| GP["God-Paste Engine"]

    GW -->|"Sequential VK_PACKET + Cadence Jitter"| Target["Target Window Buffer"]
    FPI -->|"Fast High-Throughput Clipboard / Paste Dispatch"| Target
    FPH -->|"Humanized Pauses + Focus Safety Polling"| Target
    GP -->|"Worker Process Isolated Memory Dispatch (god_copy_worker)"| Target
```

---

## Core Capabilities & UI Elements

### Interactive UI Controls (`windows/ui/`)

| Region | Selector / ID | Behavior |
| :--- | :--- | :--- |
| **Status Bar (`.status-bar`)** | `#appearance` | Cycles modes `0 -> 1 -> 2 -> 3 -> 0` (`Dark` / `Light` / `Camo Light` / `Camo Dark`). |
| **Mode Pill** | `#mode` (`data-pill="mode"`) | Switches keyboard mode between **Mirror** and **Exclusive**. |
| **Ghost Pill** | `#ghost-pill` (`data-pill="ghost"`) | Switches click-through **Solid** vs. **Ghost** (`WS_EX_TRANSPARENT`). |
| **Handle & Controls** | `#grab`, `#handle`, `[data-window]` | Grab indicator dot, drag bar (double-click toggles height), fullscreen, and close/hide. |
| **Home (`#home`)** | `#home-search`, `[data-app]` grid, `#btn-cicadalive` | URL/search bar + 4-column icons (`ChatGPT`, `Claude`, `Gemini`, `Local AI`, `Chrome`, `Ghost Typer`, `CicadaLive`). |
| **Web Views & Popups** | `#browser` (`#url-form`, `#url`, `#reload`, `#progress`), `#chatgpt`, `#claude`, `#gemini`, `#popup` | Isolated persistent WebView2 sessions with dedicated OAuth/signin modal host (`#popup-slot`). |
| **Local AI (`#localai`)** | `#local-messages`, `#local-input`, `#local-send` | Offline LLM chat proxied over WinHTTP to local `llama-server` (`127.0.0.1:9931`, `Qwen2.5-3B-Instruct-Q4_K_M.gguf`). |
| **CRONQ Live (`#live`)** | `#live-start`, `#live-pause`, `#live-stop`, `#live-answer-now`, `#live-keys-btn`, `#live-transcript-list`, `#live-answer-view`, `#live-input` | Dual audio capture + Deepgram STT + Gemini / Groq / LocalAI streaming Q&A transcript UI. |
| **Ghost Typer (`#ghost`)** | `#editor`, `#count`, `.engine-btn` (`0..3`), `#human`, `#safe`, `[data-speed]`, `#ghost-status`, `#eta`, `#start` | Multi-engine text insertion workbench with countdown and `16ms` focus-loss guard. |
| **Bottom Nav (`.bottom-nav`)** | `#back`, `[data-app="home"]`, `[data-action="reset"]`, `#typer`, `#snap` | Back navigation, Home view, **Universal Reset** (Home + Mirror + Solid + Mode `0` Dark), Ghost Typer toggle, and Snap capture. |

### Native Desktop Engineering Features
- **Non-Activating Overlay (`WS_EX_NOACTIVATE` + `focus_guard.cpp`):** Click, scroll, browse AI replies, and configure controls without stripping keyboard focus from your active IDE or editor.
- **Z-Order Resilience (`raise.cpp`):** Re-asserts topmost placement via WinEvent hooks and `100ms` watchdog checks while skipping taskbar, XAML hosts, and click-through layered windows.
- **Presentation & Capture Privacy:** Applies `SetWindowDisplayAffinity(..., WDA_EXCLUDEFROMCAPTURE)` (`hide_from_capture = true`), removes taskbar tabs via `ITaskbarList::DeleteTab` + `WS_EX_TOOLWINDOW`, and strips native HTML `title` tooltips so nothing leaks into screen shares.
- **Unified Arrow Cursor:** Enforces `IDC_ARROW` across the native chrome, resize borders, and embedded WebView2 surfaces.
- **Clean Unoccluded Capture (`snap.cpp`):** `Alt+P` (`Alt+O` / `Alt+Shift+O` experimental WGC) temporarily pauses capture exclusion cleanly, captures PNG output to clipboard, and restores protection automatically.

---

## Input Matrix, Mouse Macros & CLI

### Global Hotkeys & Hardware Mouse Bindings (`hotkey.cpp`)

| Input | Action | Description |
| :--- | :--- | :--- |
| `Alt + C` / `Shift + C` / `Mouse XBUTTON2` | Toggle Overlay (`Id::Toggle`) | Shows/hides the overlay without stealing focus (`toggle_key = c` default). |
| `Alt + Shift + C` or `Alt + X` | Cycle Camouflage (`Id::Camouflage`) | Automatically avoids collision when `toggle_key = c` via `ToggleUsesC()`. |
| `Alt + T` | Toggle Light / Dark (`Id::Tone`) | Flips Dark/Light text & palette while keeping Solid or Camouflage state. |
| `Alt + G` | Toggle Ghost Click-Through (`Id::Ghost`) | Enables/disables `WS_EX_TRANSPARENT` click pass-through. |
| `Alt + A` / `Alt + S` | Opacity - / + (`OpacityDec` / `Inc`) | Modulates overlay opacity between `0.20` and `1.00`. |
| `Alt + F` / `Alt + D` | Fullscreen / Default Size | Toggles fullscreen or restores default dimensions. |
| `Alt + Left` / `Alt + Right` | Dock Left / Right | Anchors overlay to bottom-left or bottom-right and saves corner. |
| `Alt + M` | Toggle Mirror / Exclusive (`Id::Mode`) | Switches keyboard input routing mode. |
| `Alt + W` / `Mouse XBUTTON1` | Start Ghost Typer (`Id::GhostWrite`) | Executes active insertion engine into foreground buffer. |
| `Alt + P` | Clean Frame Capture (`Id::Snap`) | Copies underlying screen frame behind overlay as PNG to clipboard. |
| `Alt + O` / `Alt + Shift + O` | Experimental WGC Snap / Window Snap | Windows 10/11 Graphics Capture path. |
| `Ctrl + Alt + C` / `Ctrl + Alt + V` | God Copy / God Paste | Worker-isolated selection read and retained paste. |
| `Alt + K` -> `Alt + K + X` | Lock / Unlock Chord | Hides overlay and locks other hotkeys until `Alt + K + X`. |
| `Alt + Shift + K` | Kill Switch Prompt | Press `Enter` to quit/purge or `Esc` to cancel. |

### Command-Line Control (`cronq.exe`)

```cmd
cronq status                 :: Print VISIBLE, APP, APPEARANCE, MODE, GHOST, LOCKED state
cronq show / cronq hide      :: Show or hide overlay
cronq reset                  :: Universal Reset (Home + Mirror + Solid + Mode 0 Dark)
cronq --ghost on|off         :: Enable or disable click-through Ghost mode
cronq --mode mirror|exclusive:: Switch keyboard routing mode
cronq --app <name>           :: Switch view: home, chatgpt, claude, gemini, localai, browser
cronq --load <url>           :: Open URL in built-in browser view
cronq --opacity <0.2..1.0>   :: Set overlay opacity
cronq --size <w> <h>         :: Set overlay width & height
cronq kill                   :: Stop running daemon cleanly
```

---

## Technical Specifications

| Parameter | Windows Implementation | Linux Implementation |
| :--- | :--- | :--- |
| **Core Language** | C++17 (Native Win32 Subsystem) | C11 (GNU / POSIX) |
| **Rendering Host** | Microsoft Edge WebView2 (Evergreen) | WebKitGTK 4.1 |
| **Compositing / Alpha** | DWM Glass (`DwmExtendFrameIntoClientArea`) + `WS_EX_LAYERED` | X11 Compositor / Cairo Alpha |
| **Input Capture** | `WH_KEYBOARD_LL` & `WH_MOUSE_LL` | X11 / XInput2 Record Protocol |
| **Click-Through Routing** | `WS_EX_TRANSPARENT` + `LWA_COLORKEY` (Ghost mode only) | X11 XShape Extension |
| **Text Dispatch** | `SendInput` (`VK_PACKET`), Clipboard / `god_copy_worker` | X11 XTest Protocol + `xdotool`/`xclip` |
| **IPC** | Windows Named Pipes + Win32 `WM_CRONQ_*` Messages | POSIX Domain Sockets |

---

## Configuration Architecture (`config.ini`)

Runtime settings are saved at `%APPDATA%\cronq\config.ini` (and logs at `%LOCALAPPDATA%\cronq\cronq.log`):

```ini
[General]
width = 360
height = 640
corner = bottom-left
opacity = 1.0
start_visible = true
default_key_mode = mirror

[Appearance]
mode = 0                  ; 0: Solid Dark, 1: Solid Light, 2: Camo Light, 3: Camo Dark
hide_from_capture = true

[GhostTiming]
human = 1                 ; 1: Human-like delays enabled, 0: Direct
speed = 0                 ; 0: Slow, 1: Moderate, 2: Fast
safe = 1                  ; 1: Abort on external focus switch
engine = 0                ; 0: Ghost Writer, 1: ForcePaste Instant, 2: ForcePaste Human, 3: God-Paste
```

> Default config keys must maintain strict parity with Linux (`src/config.c`) and `shared/fixtures/config_defaults.ini`. See **[AGENT.md](./AGENT.md)** before modifying defaults.

---

## Build, Install & Verification Suite

Full CMD / PowerShell / Git / Portable install instructions live in **[INSTALL.md](./INSTALL.md)**.

### Verification Suite (`25 / 25` Passing)

```cmd
cmake -S windows -B windows\build -A x64 -DCRONQ_UIACCESS=ON
cmake --build windows\build --config Release -j
ctest --test-dir windows\build -C Release --output-on-failure
```

| Test Group | Targets |
| :--- | :--- |
| **System Hardening & DX Hook** | `hardening_test` (verifies `LoadLibraryW(cronq_dx_hook.dll)`, D3D11/DXGI vtable hook init, `Local\CronqDxFrame` shared-memory publish, clean `FreeLibrary`, and `HardenProcessDacl` `PROCESS_TERMINATE` denial) |
| **Parity & Regression Guards** | `config_key_parity`, `transparent_click_guard` (protects DWM clickable transparency, visible UI controls, `Alt+X`/`Alt+Shift+C` camouflage bindings, WebView2 transparent fill, and `UniversalReset()` mode reset) |
| **Config & Serialization** | `config_parser`, `parity_config`, `ini_writer_test` |
| **Input, Engines & Logic** | `ghost_logic_test`, `god_copy_protocol_test`, `key_translate_test`, `input_logic_test`, `lock_logic_test` |
| **Window, Capture & Core** | `geometry_test`, `theme_logic_test`, `browser_logic_test`, `capture_logic_test`, `snap_logic_test`, `image_logic_test`, `image_codec_test`, `jsonlite_test`, `log_rotate_test`, `crash_report_test`, `recovery_logic_test`, `purge_logic_test`, `update_logic_test`, `live_logic_test` |

---

## Windows 11 System-Level Architecture

- **UIAccess + DirectComposition (`cronqw_uia.exe`):** Runs in `ZBID_UIACCESS` using `ICoreWebView2Environment3::CreateCoreWebView2CompositionController` (`DCompositionCreateDevice`), staying above standard `HWND_TOPMOST`, Admin windows, and borderless fullscreen apps while keeping `WS_EX_LAYERED` off in composition mode.
- **`CronqSvc` `SYSTEM` Watchdog (`cronqsvc.exe`):** Runs as `LocalSystem` with `SeDebugPrivilege`, reads the active console session (`WTSGetActiveConsoleSessionId` -> `WTSQueryUserToken` -> `TokenLinkedToken`), sets `TokenUIAccess = 1`, and launches `cronqw.exe --supervise` with full Admin + UIAccess privileges and `500 ms` auto-respawn.
- **Multi-Desktop Switcher (`OpenInputDesktop`):** `CronqSvc` monitors desktop switches every `1 s` and spawns `cronqw.exe --daemon --secondary` (using an isolated `webview-sec` profile) onto custom app desktops (`Default`, `Winlogon`, and `Disconnect` skipped).
- **DX11 Exclusive-Fullscreen Hook (`cronq_dx_hook.dll`):** Patches `IDXGISwapChain::Present()` and `ResizeBuffers()` via COM vtable hooking and composites `Local\CronqDxFrame` onto the backbuffer. Attach manually via `cronq attach <pid|exe>` or automatically on launch via `cronq watch <exe>` (`dx_targets.txt`).
- **Process, Capture & Cursor Hardening:**
  - `HardenProcessDacl()` denies `PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME` to `Everyone` and ignores unsolicited external `WM_CLOSE`.
  - `AddClipboardFormatListener` preserves `CF_UNICODETEXT` if another app clears the clipboard.
  - `WDA_EXCLUDEFROMCAPTURE` hides the overlay from screen capture, and `WM_SETCURSOR` / `add_CursorChanged` lock the cursor to `IDC_ARROW` so no `I`-beam or hand cursor shape leaks during screen sharing.

---

## Troubleshooting & Error Fixes

| Error / Symptom | Root Cause | Fix |
| :--- | :--- | :--- |
| **`code 740` (`ERROR_ELEVATION_REQUIRED`) loop in `crash.log`** | `CreateProcessW` cannot launch a `uiAccess="true"` binary directly. | `Spawn()` falls back to `ShellExecuteExW` (`SEE_MASK_NOCLOSEPROCESS`) for both supervisor and fire-and-forget launches. |
| **`CreateCoreWebView2Controller hr=0x80070057` on UIAccess** | Medium-integrity `msedgewebview2.exe` cannot parent a child HWND into a High-integrity UIAccess window. | Build with `-DCRONQ_UIACCESS=ON` (`cronqw_uia.exe`), which uses `CreateCoreWebView2CompositionController` + DirectComposition. |
| **Black / blank dark rectangle in composition mode** | `WS_EX_LAYERED` (`SetLayeredWindowAttributes`) redirects the parent HWND through GDI and suppresses child DComp visuals. | `overlay.cpp` omits/clears `WS_EX_LAYERED` when `browser::IsCompositionHosting()` is active. |
| **Task Scheduler error `0x800702E4` (`2147943140`)** | Task Scheduler launches executables via `CreateProcessAsUser` without `TokenUIAccess=1`. | Use `CronqSvc` (`cronqsvc.exe`), which duplicates `TokenLinkedToken` and calls `SetTokenInformation(TokenUIAccess = 1)`. |
| **`WebView2` `0x800700AA` on `--secondary` desktop** | Two `cronqw.exe` instances sharing the same `userDataFolder` lock the profile. | `--secondary` isolates WebView2 into `%LOCALAPPDATA%\cronq\webview-sec`. |
| **`Stop-Process -Name cronqw` returns `Access is denied`** | `HardenProcessDacl()` intentionally denies `PROCESS_TERMINATE` to non-`SeDebugPrivilege` callers. | Stop cleanly via `cronq kill` (for `--daemon`) and `taskkill /F /IM cronqw.exe` (or `Stop-Service CronqSvc`) in Administrator PowerShell. |
| **`UIAccess` ignored / stays behind Admin windows** | Windows ignores `uiAccess="true"` if the binary is unsigned, untrusted, or outside `Program Files`. | Sign with a trusted cert in `Cert:\LocalMachine\Root` + `TrustedPublisher` and run from `C:\Program Files\Cronq\`. |
| **`cronq attach` fails on 32-bit target or `CIG` app** | `cronq_dx_hook.dll` is x64; `CIG` / kernel anti-cheat blocks unsigned/self-signed DLLs. | `IsWow64Process` rejects 32-bit targets cleanly; `GetExitCodeThread` reports `LoadLibraryW` failures (`modBase == 0`). |
| **`DXGI_ERROR_DEVICE_REMOVED` / `DEVICE_RESET` in DX11 hook** | Cached `ID3D11Device` / `ID3D11RenderTargetView` becomes invalid on GPU reset. | `HookPresent` calls `ReleaseRenderCache()` automatically on device-lost HRESULTs. |

---

## AI Agent Quick-Setup Guide

Agents setting up Cronq from `https://github.com/SriramGandhiS/cronqai` on a fresh Windows 11 x64 machine should execute these steps in order:

1. **Clone & Build:**
   ```cmd
   git clone https://github.com/SriramGandhiS/cronqai.git C:\cronqai
   cd C:\cronqai
   cmake -S windows -B windows\build -A x64 -DCRONQ_UIACCESS=ON
   cmake --build windows\build --config Release -j
   ctest --test-dir windows\build -C Release --output-on-failure
   ```
2. **Create/Trust Local Code-Signing Cert & Sign (Admin PowerShell):**
   - Ensure `CN=Cronq Local Development` exists in `Cert:\LocalMachine\My`, `Root`, and `TrustedPublisher`.
   - Sign `windows\build\Release\cronqw_uia.exe`, `cronqsvc.exe`, and `cronq_dx_hook.dll` with `signtool.exe`.
3. **Install to `C:\Program Files\Cronq\` & Start `CronqSvc` (Admin PowerShell):**
   - Copy `cronqw_uia.exe` -> `C:\Program Files\Cronq\cronqw.exe`, `cronq.exe`, `cronqsvc.exe`, `cronq_dx_hook.dll`, `WebView2Loader.dll`, and `windows\ui\*` -> `C:\Program Files\Cronq\ui\`.
   - Register and start `CronqSvc` (`New-Service -Name "CronqSvc" -BinaryPathName '"C:\Program Files\Cronq\cronqsvc.exe"' -StartupType Automatic`, `sc.exe failure CronqSvc reset= 0 actions= restart/1000/restart/1000/restart/1000`, `Start-Service CronqSvc`).
4. **Verify:** Confirm `Get-Service CronqSvc` is `Running`, `Get-Process cronqw` is active, and `%LOCALAPPDATA%\Cronq\cronq.log` logs `(composition)` controllers with `hr=0x00000000`.

---

## Disclaimers & Intended Use

Cronq AI is built for developer productivity, offline/online AI reference workflows, accessibility, and automated testing. Users are responsible for complying with applicable software and environment policies.
