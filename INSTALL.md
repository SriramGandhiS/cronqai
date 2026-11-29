# Cronq Quick Install Guide (Windows 10 / 11 x64)

Short, copy-paste installation guide with multiple variations so anyone can install, run, modify, or rebuild Cronq in minutes.

For architecture diagrams, screenshots, UI elements, hotkeys, and features see [README.md](./README.md). For agent lessons & bug-fix invariants see [AGENT.md](./AGENT.md).

---

## Requirements

- **OS:** Windows 10 (build 19041 / 2004+) or Windows 11 (x64)
- **Git** (`git`)
- **CMake 3.20+** (`cmake`)
- **Visual Studio 2022** or **Visual Studio 2022 Build Tools** (Desktop development with C++ workload)
- **WebView2 Runtime** (pre-installed on Windows 11; on Windows 10, install the Microsoft Edge WebView2 Evergreen Runtime)
- **Python 3** (optional, required only if running `ctest` parity and guard checks)

---

## Option 1: CMD Quick Install (Copy-Paste)

### 1A. Fresh Install from Scratch (Command Prompt)

Open `cmd.exe` in the folder where you want the source code and run:

```cmd
git clone https://github.com/SriramGandhiS/cronqai.git
cd cronqai
cmake -S windows -B windows\build -A x64
cmake --build windows\build --config Release -j
powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

### 1B. CMD Install Using `vcvars64.bat` + Ninja (If Configured with Ninja)

```cmd
git clone https://github.com/SriramGandhiS/cronqai.git
cd cronqai
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cmake -S windows -B windows\build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build windows\build
powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

> If you have Visual Studio Community/Pro instead of Build Tools, replace `BuildTools` with `Community` or `Professional` in the `vcvars64.bat` path.

### 1C. Fast Rebuild & Redeploy After Any Edit (Already Cloned, CMD)

Run this inside the repo root whenever you change C++, CSS, JS, or HTML files:

```cmd
cmake --build windows\build --config Release -j && powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

Or if your `windows\build` directory uses Ninja:

```cmd
cmd /c "\"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat\" && cmake --build windows\build" && powershell -NoProfile -ExecutionPolicy Bypass -File windows\installer\install.ps1
```

---

## Option 2: PowerShell Quick Install

Open PowerShell and paste:

```powershell
git clone https://github.com/SriramGandhiS/cronqai.git
Set-Location cronqai
cmake -S windows -B windows/build -A x64
cmake --build windows/build --config Release -j
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/install.ps1
```

---

## Option 3: Portable Run (No Install)

Build without installing into `%LOCALAPPDATA%`:

```cmd
git clone https://github.com/SriramGandhiS/cronqai.git
cd cronqai
cmake -S windows -B windows\build -A x64
cmake --build windows\build --config Release -j
```

Launch directly:

- Visual Studio build output: `windows\build\Release\cronqw.exe --supervise --show`
- Ninja build output: `windows\build\cronqw.exe --supervise --show`

Check status from another terminal:

```cmd
windows\build\Release\cronq.exe status
```

---

## Option 4: Create Distribution Bundle / Setup `.exe`

Package binaries (`cronq.exe`, `cronqw.exe`, `WebView2Loader.dll`, `ui/`) into `windows\dist\`:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/make-dist.ps1
```

To compile a standalone per-user Windows installer (`windows\dist\cronq-setup-<version>.exe`), install **Inno Setup** and compile `windows\installer\cronq.iss`.

---

## Verify Installation

Open a new terminal (if installed to `%LOCALAPPDATA%\Programs\Cronq`):

```cmd
cronq status
cronq show
cronq reset
```

Or launch **Cronq** from the Start Menu, then press `Alt+C` or `Shift+C` to toggle the overlay.

---

## Uninstall

Keep user config, logins, and WebView2 profile in AppData:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/uninstall.ps1
```

Remove everything including AppData settings, logs, and WebView2 profile (`Pictures\cronq` screenshots are preserved):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows/installer/uninstall.ps1 -Purge
```

## Run Tests Before Deploying

```cmd
ctest --test-dir windows\build --output-on-failure
```

(If multi-config Visual Studio generator is used, pass `-C Release` to `ctest`.)
