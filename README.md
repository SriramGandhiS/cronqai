# Cronq v1.2.1 — Windows 11/10 Overlay & Launcher

[![Author](https://img.shields.io/badge/Author-SriramGandhiS-orange.svg)](https://github.com/SriramGandhiS/cronqai)
[![Release](https://img.shields.io/badge/Release-v1.2.1-blue.svg)](https://github.com/SriramGandhiS/cronqai/releases/latest)
[![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-darkgreen.svg)](https://github.com/SriramGandhiS/cronqai)
[![CTest](https://img.shields.io/badge/CTest-26%2F26%20Passing-success.svg)](#verification)

**Cronq** is a lightweight, non-activating C++17 / Win32 + WebView2 desktop overlay (`cronqw.exe` / `cronq.exe`) managed by the single-entry **`CronqLauncher.exe`** with zero-API licensing, dual Full/Portable builds, auto-updating, and live `config.ini` hot-reloading.

- **New Install, Update, Key Activation & Error Fixes:** **[INSTALL.md](./INSTALL.md)**
- **Release Notes (`v1.2.1`):** **[windows/v1.2.1.md](./windows/v1.2.1.md)**
- **Latest Downloads:** https://github.com/SriramGandhiS/cronqai/releases/latest
- **Author & Keys:** SriramGandhiS (`iamramm8@gmail.com`)

---

## Key Changes in v1.2.1
- **License Key Gate:** Users must type a **`CRONQ-XXXX-XXXX-XXXX`** key inside `CronqLauncher.exe` (14-day UTC trial, 24-hour offline grace, HWID allowlist, and SHA-256 override hashes). Contact **`iamramm8@gmail.com`** for keys.
- **Auto-Start OFF by Default:** `CronqSvc` defaults to `Manual` (`DEMAND_START`) with zero `Run` registry keys or Startup shortcuts until enabled.
- **Rockstar-Style Launcher Flow:** Single-instance Launcher checks `manifest.json`, verifies updates & license, mints a one-time 60-second HMAC-SHA256 `--launch-token`, spawns `cronqw.exe` detached, and exits cleanly.
- **Dual Modes:**
  - **Full Install (`cronq-win64.zip`):** `C:\Program Files\Cronq`, `CronqSvc`, UIAccess + DirectComposition WebView2.
  - **Portable / College PC (`cronq-portable-win64.zip`):** `asInvoker`, zero UAC prompts, no service, all data inside `.\data\`.
- **Expanded Launcher Controls:** Auto-Start toggle, 2s Auto-Launch countdown (with Cancel), `Stable`/`Beta` Update Channel, DX11 Hook Mode (`Auto`/`Off`), `.cronqbak` Backup & Restore, Clean Cache & Logs, and Safe Exit (Stop Service).
- **Hardening & QA Fixes:** String obfuscation (`obf_str.h`), Release `/O2 /GL /Gy /GS /guard:cf /GR-` + `/LTCG /DYNAMICBASE /NXCOMPAT /GUARD:CF`, Authenticode checks (`WinVerifyTrust`), zero `.pdb` packaging, and all 20 QA audit fixes verified.

---

## Screenshots

| Home Launcher | Transparent DWM Glass | Ghost Typer |
| :---: | :---: | :---: |
| ![Home](assets/ss-home.png) | ![Transparent](assets/ss-transparent.png) | ![Ghost Typer](assets/ss-ghost.png) |

---

## Quick Start (3 Steps)

1. Download **`cronq-win64.zip`** (Full) or **`cronq-portable-win64.zip`** (Portable, No-Admin) from https://github.com/SriramGandhiS/cronqai/releases/latest and extract completely.
2. Run **`CronqLauncher.exe`**.
3. Type your **`CRONQ-XXXX-XXXX-XXXX`** key (or use an admin-whitelisted device) → click **`LAUNCH CRONQ`**.

Full step-by-step guides (including updating an existing install and fixing errors) are in **[INSTALL.md](./INSTALL.md)**.

---

## Hotkeys (`Alt + Key` defaults, customizable in Launcher)

| Hotkey | Action |
| --- | --- |
| `Alt + C` / `Shift + C` / `XBUTTON2` | Show / Hide overlay |
| `Alt + Shift + C` or `Alt + X` | Cycle Camouflage mode |
| `Alt + T` | Toggle Dark / Light tone |
| `Alt + G` | Toggle Ghost click-through |
| `Alt + A` / `Alt + S` | Opacity `-` / `+` |
| `Alt + M` | Mirror / Exclusive key mode |
| `Alt + W` / `XBUTTON1` | Start Ghost Typer |
| `Alt + P` | Clean Snap screenshot |
| `Ctrl + Alt + C` / `V` | God Copy / God Paste |
| `Alt + K` → `Alt + K + X` | Lock / Unlock chord |
| `Alt + Shift + K` | Kill switch prompt |

---

## CLI (`cronq.exe`)

```cmd
cronq status                 :: Print live overlay status
cronq show / cronq hide      :: Show or hide overlay
cronq reset                  :: Reset to Home + Mirror + Solid Dark
cronq --ghost on|off         :: Toggle click-through
cronq --mode mirror|exclusive:: Switch keyboard routing mode
cronq --opacity <0.2..1.0>   :: Set opacity
cronq --reload-config        :: Hot-reload config.ini
cronq attach <pid|exe>       :: Attach DX11 hook manually (x64)
cronq kill                   :: Stop running daemon cleanly
```

---

## Verification

```powershell
cmake -S windows -B windows/build -A x64 -DCRONQ_UIACCESS=ON -DCRONQ_WEBVIEW2=ON
cmake --build windows/build --config Release
ctest --test-dir windows/build -C Release --output-on-failure
```

- **CTest:** `26 / 26` passing (`hardening_test`, `config_key_parity`, `transparent_click_guard`, `license_gate_test`, plus 22 core logic tests)
- **Installer regressions:** `6 / 6` passing (`windows/tests/install_script_test.ps1`)
- **QA probe:** `25 / 25` passing (manifest validation, sole-key revocation, `ClockError`, token expiry/skew/tamper/replay)

---

## Author & License
Maintained solely by **SriramGandhiS** (`iamramm8@gmail.com`). Repository: https://github.com/SriramGandhiS/cronqai
