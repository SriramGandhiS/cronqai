# Cronq v1.2.1 — Install, Update & Key Activation Guide (Windows 10/11 x64)

**Author:** SriramGandhiS · **Keys & Support:** `iamramm8@gmail.com` · **Releases:** https://github.com/SriramGandhiS/cronqai/releases/latest

> **Important (v1.2.1+):** Cronq now launches exclusively through **`CronqLauncher.exe`**. Direct launches of `cronqw.exe` redirect automatically to the Launcher. Every new user must enter a valid **`CRONQ-XXXX-XXXX-XXXX`** license key (14-day UTC trial with 24-hour offline grace) unless their device HWID is whitelisted by the admin.

---

## 1. New Installation (Recommended — Zero Build Needed)

### Full Install (Admin · UIAccess + Optional `CronqSvc`)
1. Download **`cronq-win64.zip`** from https://github.com/SriramGandhiS/cronqai/releases/latest.
2. Extract the entire zip into a folder (for example `C:\Users\<You>\Downloads\cronq-win64`).
3. Right-click **`CronqLauncher.exe`** → **Run as administrator** (accept the UAC prompt).
4. In **Setup & Launch**:
   - Click **`INSTALL CRONQ NOW`** (installs binaries to `C:\Program Files\Cronq\`, sets up WebView2 if missing, signs UIAccess binaries, and updates shortcuts to `CronqLauncher.exe`).
   - Auto-start is **OFF by default** (`CronqSvc` stays `Manual`). Enable **Auto-Start on Windows Boot** only if you want it running on startup.
5. Under **License & Access**, type your **`CRONQ-XXXX-XXXX-XXXX`** key and click **`ACTIVATE / UNLOCK`**.
   - Need a key? Click **Copy HWID** in the **System** tab and send it to **`iamramm8@gmail.com`**.
6. Click **`LAUNCH CRONQ`**. The Launcher hands off a one-time `--launch-token`, spawns the overlay, and closes itself completely.

---

## 2. Update an Existing Installation

### Option A — Inside Cronq Launcher (Automatic, Recommended)
1. Open **`C:\Program Files\Cronq\CronqLauncher.exe`**.
2. Wait ~2 seconds for the update check against `manifest.json`.
3. When the orange **`UPDATE & RESTART`** banner appears at the top, click it.
   - Downloads the matching zip (`cronq-win64.zip` or `cronq-portable-win64.zip`), verifies SHA-256, backs up the old files, replaces binaries safely (preserving `config.ini`, `dx_targets.txt`, and `license.dat`), rolls back automatically if anything fails, cleans temp files, and restarts the Launcher.

### Option B — Manual Update in Admin PowerShell 5.1 (From Extracted Zip or Build `dist\`)
```powershell
Stop-Service CronqSvc -Force -ErrorAction SilentlyContinue
& "C:\Program Files\Cronq\cronq.exe" kill 2>$null
Start-Sleep 2
Copy-Item "path\to\cronqw_uia.exe" "C:\Program Files\Cronq\cronqw.exe" -Force
Copy-Item "path\to\cronq.exe","path\to\cronqsvc.exe","path\to\cronq_dx_hook.dll","path\to\CronqLauncher.exe" "C:\Program Files\Cronq\" -Force
Copy-Item "path\to\ui\*" "C:\Program Files\Cronq\ui\" -Recurse -Force
sc.exe config CronqSvc start= demand
Remove-ItemProperty "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run" -Name "Cronq" -ErrorAction SilentlyContinue
```

*(Note: in PowerShell 5.1 use `;` between commands, never `&&`.)*

---

## 3. Portable / College PC Mode (No-Admin · USB / Any Drive)

1. Download **`cronq-portable-win64.zip`** from https://github.com/SriramGandhiS/cronqai/releases/latest.
2. Extract to any writable folder (USB drive, `D:\CronqPortable`, etc.). Keep **`portable.flag`** beside **`CronqLauncher.exe`**.
3. Run **`CronqLauncher.exe`** normally — **zero UAC prompts**, no `CronqSvc`, no Registry writes, and all settings/logs/keys stay inside **`.\data\`**.
4. DX11 Hook Mode defaults to **`Off`** in Portable Mode.
5. Enter your **`CRONQ-XXXX-XXXX-XXXX`** key (or override code) → click **`LAUNCH CRONQ`**.

---

## 4. Launcher Settings Overview

| Setting | Default | What It Does |
| --- | --- | --- |
| **Auto-Start on Windows Boot** | `OFF` | Switches `CronqSvc` between `Manual` (`DEMAND_START`) and `Automatic` (hidden in Portable Mode). |
| **Auto-Launch After Checks** | `OFF` | Rockstar-style 2-second countdown with **Cancel** after checks pass, then launches & exits. |
| **Update Channel** | `Stable` | Switch between published releases (`Stable`) and prereleases (`Beta`). |
| **DX11 Hook Mode** | `Auto` (`Off` Portable) | Toggles `dx_targets.txt` exclusive-fullscreen hooking. |
| **Backup & Restore Config** | — | Saves/restores `config.ini` + `dx_targets.txt` as `.cronqbak` (validates INI & handles CRLF). |
| **Clean Cache & Logs** | — | Clears old logs, snaps, `.old`/`.dmp`, and `%TEMP%\cronq*` without touching `config.ini` or `license.dat`. |
| **Safe Exit (Stop Service)** | — | Clears active session, stops `cronqw.exe`, and stops `CronqSvc`. |

---

## 5. Build from Source (Developers)

**Requirements:** Windows 10 (build 19041+) or Windows 11 x64, Git, CMake 3.20+, Visual Studio 2022/2026 Build Tools (C++ workload), Python 3 (optional for parity tests).

```powershell
git clone https://github.com/SriramGandhiS/cronqai.git
Set-Location cronqai
cmake -S windows -B windows/build -A x64 -DCRONQ_UIACCESS=ON -DCRONQ_WEBVIEW2=ON
cmake --build windows/build --config Release
ctest --test-dir windows/build -C Release --output-on-failure
```

Stage both distribution zips (`windows\cronq-win64.zip` and `windows\cronq-portable-win64.zip`):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/make-dist.ps1
```

---

## 6. Troubleshooting & Common Error Fixes

| Symptom / Error | Cause | Fix |
| --- | --- | --- |
| **`Locked (network_error)` / `HTTP 404`** | Cannot reach `manifest.json` or no release uploaded yet. | Check internet connection and click **Retry**; if you host a fork, ensure `manifest.json` is uploaded to the latest GitHub Release. |
| **`Locked (need_key)` / `expired` / `revoked`** | Key missing, invalid, revoked, or 14-day trial ended. | Enter a valid `CRONQ-XXXX-XXXX-XXXX` key, or click **Copy HWID** and email `iamramm8@gmail.com`. |
| **`Locked (clock_error)`** | PC clock rolled backward while offline. | Restore automatic UTC date/time in Windows Settings or reconnect to the internet. |
| **`'Copy' ... token '&&' is not valid`** | CMD syntax pasted into PowerShell 5.1. | Use `;` instead of `&&`, or run inside Command Prompt (`cmd.exe`). |
| **`Access is denied` replacing `cronqw.exe`** | `CronqSvc` or `cronqw.exe` is still running (`HardenProcessDacl()` protects against unprivileged kills). | Click **Safe Exit (Stop Service)** in the Launcher, or run `Stop-Service CronqSvc -Force` + `cronq.exe kill` in Admin PowerShell. |
| **Direct click on `cronqw.exe` opens Launcher** | Expected behavior — direct execution without `--launch-token` is blocked. | Always open Cronq via **`CronqLauncher.exe`** (desktop shortcut updated automatically during install/repair). |
| **Missing `WebView2Loader.dll`** | Zip was run without extracting all files. | Extract the entire zip into a folder first — never run `CronqLauncher.exe` from inside the zip viewer. |

---

## 7. Uninstall

Keep config and license data:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/uninstall.ps1
```

Remove binaries and AppData settings/logs:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/uninstall.ps1 -Purge
```
