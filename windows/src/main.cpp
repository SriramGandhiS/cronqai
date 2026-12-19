#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
// cronq for Windows.
//   cronq.exe   console build: the command line tool (same commands as the Linux `cronq` script/binary)
//   cronqw.exe  windowless build: the overlay itself (autostart, Start Menu, supervisor)
#include "app.h"
#include "browser.h"
#include "focus_guard.h"
#include "ghost.h"
#include "god_copy.h"
#include <objbase.h>
#include "common.h"
#include "config.h"
#include "hotkey.h"
#include "input.h"
#include "ipc.h"
#include "license_gate.h"
#include "obf_str.h"
#include "overlay.h"
#include "raise.h"
#include "snap.h"
#include "version.h"
#include "crash_handler.h"
#include "recovery_logic.h"
#include "purge.h"
#include "update.h"
#include "theme.h"

#include <shellapi.h>
#include <tlhelp32.h>
#include <fstream>
#include <algorithm>
#include <aclapi.h>
#pragma comment(lib, "advapi32.lib")

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace cronq;

namespace {

const char* const kVersion = CRONQ_VERSION_FULL;

// ---------------------------------------------------------------- helpers

std::vector<std::string> GetArgs() {
    std::vector<std::string> out;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return out;
    for (int i = 1; i < argc; i++) out.push_back(Narrow(argv[i]));
    LocalFree(argv);
    return out;
}

std::wstring SelfPath() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return std::wstring(buf, n);
}

#ifndef CRONQ_UIACCESS
std::wstring DirOf(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : path.substr(0, slash);
}

bool FileExists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// The windowless overlay executable that sits next to cronq.exe; falls back to the running exe.
#endif

std::wstring OverlayExe() {
#ifdef CRONQ_UIACCESS
    return SelfPath();
#else
    std::wstring sibling = DirOf(SelfPath()) + L"\\cronqw.exe";
    return FileExists(sibling) ? sibling : SelfPath();
#endif
}

std::wstring Quote(const std::wstring& s) {
    std::wstring out = L"\"";
    for (wchar_t c : s) {
        if (c == L'"') out += L'\\';
        out += c;
    }
    out += L"\"";
    return out;
}

bool Spawn(const std::wstring& exe, const std::wstring& args, DWORD flags, HANDLE* processOut) {
    std::wstring cmd = Quote(exe) + L" " + args;
    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi)) {
        if (GetLastError() == ERROR_ELEVATION_REQUIRED) {
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
            sei.lpFile = exe.c_str();
            sei.lpParameters = args.c_str();
            sei.nShow = SW_HIDE;
            if (ShellExecuteExW(&sei)) {
                if (processOut) {
                    if (!sei.hProcess) {
                        SetLastError(ERROR_ACCESS_DENIED);
                        return false;
                    }
                    *processOut = sei.hProcess;
                } else if (sei.hProcess) {
                    CloseHandle(sei.hProcess);
                }
                return true;
            }
        }
        return false;
    }
    CloseHandle(pi.hThread);
    if (processOut)
        *processOut = pi.hProcess;
    else
        CloseHandle(pi.hProcess);
    return true;
}

bool HasShowFlag(const std::vector<std::string>& args) {
    for (const std::string& a : args) {
        if (a == "--show" || a == "show") return true;
    }
    return false;
}

void EnableDpiAwareness() {
    typedef BOOL(WINAPI * SetCtxFn)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    SetCtxFn setCtx =
        user32 ? reinterpret_cast<SetCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))
               : nullptr;
    if (setCtx) {
        if (setCtx(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)))) return;  // per-monitor v2
        if (setCtx(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-3)))) return;  // per-monitor v1
    }
    typedef BOOL(WINAPI * SetAwareFn)(void);
    SetAwareFn aware =
        user32 ? reinterpret_cast<SetAwareFn>(GetProcAddress(user32, "SetProcessDPIAware")) : nullptr;
    if (aware) aware();
}

// ---------------------------------------------------------------- daemon

BOOL WINAPI ConsoleCtrlHandler(DWORD) {
    HWND h = overlay::Hwnd();
    if (h) PostMessageW(h, WM_CRONQ_QUIT, 0, 0);
    return TRUE;
}

// Block external non-privileged OpenProcess(PROCESS_TERMINATE / PROCESS_SUSPEND_RESUME) calls
// while preserving SYNCHRONIZE / PROCESS_QUERY_LIMITED_INFORMATION for RunSupervisor and IPC quit.
void HardenProcessDacl() {
    SID_IDENTIFIER_AUTHORITY worldAuth = SECURITY_WORLD_SID_AUTHORITY;
    PSID everyone = nullptr;
    if (!AllocateAndInitializeSid(&worldAuth, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &everyone)) return;
    PACL oldDacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
                        nullptr, nullptr, &oldDacl, nullptr, &sd) == ERROR_SUCCESS) {
        EXPLICIT_ACCESSW ea{};
        ea.grfAccessPermissions = PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME;
        ea.grfAccessMode = DENY_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
        ea.Trustee.ptstrName = static_cast<LPWSTR>(everyone);
        PACL newDacl = nullptr;
        if (SetEntriesInAclW(1, &ea, oldDacl, &newDacl) == ERROR_SUCCESS && newDacl) {
            SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
                            nullptr, nullptr, newDacl, nullptr);
            LocalFree(newDacl);
        }
        if (sd) LocalFree(sd);
    }
    FreeSid(everyone);
}

int RunDaemon(bool forceVisible, bool secondary = false) {
    crash_handler::Install();
    HardenProcessDacl();
    browser::SetSecondary(secondary);
    HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(apartment)) {
        LogErr("MAIN", "CoInitializeEx hr=0x%08lX", apartment);
        return 1;
    }
    struct Apartment {
        ~Apartment() { CoUninitialize(); }
    } apartmentScope;
    EnableDpiAwareness();
    Log("MAIN", "=== Starting Cronq (%s) ===", kVersion);

    if (!config::Init()) {
        LogErr("MAIN", "Failed to initialize configuration.");
        return 1;
    }
    const AppConfig& cfg = config::Get();
    bool startVisible = cfg.startVisible || forceVisible;

    // Single instance: the pipe can only be created once per user.
    if (!secondary && !ipc::StartServer()) return 0;  // exit 0 so a supervisor does not restart-loop

    raise::Init();

    if (!overlay::Init(startVisible)) {
        LogErr("MAIN", "Failed to initialize overlay window.");
        ipc::StopServer();
        // Capture protection unavailable: restarting cannot fix it, so tell the supervisor to stop.
        return overlay::RefusedForCapture() ? (int)recovery_logic::kExitNoRestart : 1;
    }
    ipc::SetTarget(overlay::Hwnd());

    input::Init(overlay::Hwnd());
    input::SetKeyMode(cfg.defaultKeyMode);
    ghost::Init();
    snap::Init();

    if (!hotkey::Init(overlay::Hwnd())) {
        LogErr("MAIN", "Failed to initialize global hotkey system.");
        snap::Cleanup();
        god_copy::Cleanup();
        ghost::Cleanup();
        input::Cleanup();
        raise::Cleanup();
        ipc::StopServer();
        overlay::Cleanup();
        return 1;
    }
    focus_guard::Init(overlay::Hwnd());
    theme::Init();
    browser::Init(overlay::Hwnd());
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    if (!startVisible) {
        Log("MAIN", "Cronq started in BACKGROUND mode (hidden). Press Alt+%c to show it, or run: cronq show",
            (char)toupper(cfg.toggleKey));
    }

    Log("MAIN", "Entering main loop.");
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    Log("MAIN", "Shutdown: performing clean teardown...");
    theme::Cleanup();
    god_copy::Cleanup();
    ghost::Cleanup();
    snap::Cleanup();
    input::Cleanup();
    hotkey::Cleanup();
    focus_guard::Cleanup();
    browser::Cleanup();
    raise::Cleanup();
    if (!secondary) ipc::StopServer();  // waits (briefly) for an in-flight reply such as KILL's "OK"
    overlay::Cleanup();
    Log("MAIN", "Clean exit completed.");
    return 0;
}

// ---------------------------------------------------------------- supervisor

void AppendCrashLog(DWORD code, int64_t delayMs) {
    std::wstring path = DataDir() + L"\\crash.log";
    FILE* f = _wfopen(path.c_str(), L"a");
    if (!f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] Cronq crashed/exited with code %lu. Restarting in %llds...\n",
            t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, (unsigned long)code,
            (long long)(delayMs / 1000));
    fclose(f);
}

int RunSupervisor(const std::vector<std::string>& passthrough) {
    HardenProcessDacl();
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\CronqSupervisor");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        // Another supervisor is already watching; a Start Menu launch still means "show it".
        std::string resp;
        if (HasShowFlag(passthrough)) ipc::Send("SHOW", &resp);
        CloseHandle(mutex);
        return 0;
    }
    // Quick repeated failures back off 2 s, 4 s ... 60 s instead of restarting every 2 s forever.
    recovery_logic::Backoff backoff(2000, 4000, 60000, 60000);

    // Only the first launch honours --show: a crash restart must not pop the overlay up on screen.
    std::wstring firstArgs = L"--daemon", restartArgs = L"--daemon";
    for (const std::string& a : passthrough) {
        firstArgs += L" " + Quote(Widen(a));
        if (a != "--show" && a != "show") restartArgs += L" " + Quote(Widen(a));
    }
    std::wstring exe = OverlayExe();

    for (bool first = true;; first = false) {
        const std::wstring& args = first ? firstArgs : restartArgs;
        HANDLE proc = nullptr;
        if (!Spawn(exe, args, 0, &proc)) {
            const DWORD error = GetLastError();
            const int64_t delay = backoff.Next(NowUs() / 1000);
            AppendCrashLog(error, delay);
            Sleep(static_cast<DWORD>(delay));
            continue;
        }
        WaitForSingleObject(proc, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(proc, &code);
        CloseHandle(proc);

        // Clean exit (`cronq kill`, Ctrl+C) or a failure a restart cannot fix: stop supervising.
        if (!recovery_logic::ShouldRestart(code)) break;
        const int64_t delay = backoff.Next(NowUs() / 1000);
        AppendCrashLog(code, delay);
        Sleep(static_cast<DWORD>(delay));
    }
    if (mutex) CloseHandle(mutex);
    return 0;
}

// ---------------------------------------------------------------- CLI

int Remote(const std::string& cmd, const char* okMessage, bool printResponse = false) {
    std::string resp;
    if (!ipc::Send(cmd, &resp)) {
        fprintf(stderr, "Error: Cronq is not running.\n");
        return 1;
    }
    if (printResponse)
        printf("%s", resp.c_str());
    else if (okMessage)
        printf("%s\n", okMessage);
    return 0;
}

int Help(const char* prog) {
    printf("Usage: cronq [OPTIONS] or %s [OPTIONS]\n", prog);
    printf("Quick commands:\n");
    printf("  cronq                 Bring up overlay (launch if not running)\n");
    printf("  cronq kill            Kill running overlay daemon\n");
    printf("Options / Subcommands:\n");
    printf("  --show, show                  Show / bring up overlay\n");
    printf("  --hide, hide                  Hide running overlay\n");
    printf("  --toggle, toggle              Toggle visibility of running overlay\n");
    printf("  --kill, kill                  Kill running overlay daemon\n");
    printf("  --status, status              Query running overlay status\n");
    printf("  --snap, snap                  Capture screenshot (excluding overlay) to clipboard & disk\n");
    printf("  --snap-wgc, snap-wgc          Temporary Windows 11 WGC screenshot test (Alt+O)\n");
    printf("  --snap-wgc-window             Foreground-window WGC test (Alt+Shift+O)\n");
    printf("  --mode [m|e]                  Set or cycle typing mode (mirror / exclusive)\n");
    printf("  --ghost [on|off]              Set or toggle GHOST click-through mode\n");
    printf("  --app <name>                  Switch app view (home, chatgpt, claude, gemini, localai, browser)\n");
    printf("  --load <url>                  Load URL in browser\n");
    printf("  --back                        Navigate back in current app (or home if at start)\n");
    printf("  --home                        Return to two-app home screen\n");
    printf("  --reload                      Reload active webview\n");
    printf("  --reset, reset                Reset overlay to new-like state (clear history, reload apps)\n");
    printf("  --opacity <val>               Set overlay opacity (0.20 to 1.00)\n");
    printf("  --size <w> <h>                Set overlay dimensions in pixels\n");
    printf("  --fullscreen                  Toggle fullscreen mode\n");
    printf("  --default-size                Reset overlay to default dimensions (360x640)\n");
    printf("  --get-geometry                Print current overlay geometry (X, Y, W, H)\n");
    printf("  --get-entry                   Print current text from Test Input\n");
    printf("  --has-modal                   Query if an internal modal popup is displayed\n");
    printf("  --close-modal                 Close internal modal popup if displayed\n");
    printf("  --ghost-write                 Trigger Ghost Writer keyboard injection\n");
    printf("  --paste                       Trigger paste into overlay (entry or active webview)\n");
    printf("  --reload-config               Reload configuration from config.ini\n");
    printf("  update [--yes]                Check GitHub for a newer version and install it (manual only)\n");
    printf("  --version                     Print the version\n");
    printf("  --help, -h                    Show this help text\n");
    printf("Windows only:\n");
    printf("  --daemon                      Run the overlay in this process (no background launch)\n");
    printf("  --supervise                   Run the overlay and restart it if it crashes\n");
    return 0;
}

#ifdef CRONQ_CONSOLE
// cronq.exe: start the overlay in the background (hidden console-less process) and wait for it.
int LaunchBackground(bool show) {
    std::wstring args = L"--daemon";
    if (show) args += L" --show";
    if (!Spawn(OverlayExe(), args, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr)) {
        fprintf(stderr, "Cronq: Failed to start (error %lu).\n", GetLastError());
        return 1;
    }
    for (int i = 0; i < 30; i++) {
        std::string resp;
        if (ipc::Send("STATUS", &resp)) {
            printf("Cronq: Started and brought up.\n");
            return 0;
        }
        Sleep(100);
    }
    printf("Cronq: Failed to start. Check %s for details.\n", Narrow(DataDir() + L"\\cronq.log").c_str());
    return 1;
}
#endif

int StartOrShow(const std::vector<std::string>& args) {
    bool show = args.empty() || HasShowFlag(args);
    std::string resp;
    if (show && ipc::Send("SHOW", &resp)) {
        printf("Cronq: %s\n", args.empty() ? "Brought up." : "Overlay shown.");
        return 0;
    }
#ifdef CRONQ_CONSOLE
    return LaunchBackground(true);
#else
    return RunDaemon(true);
#endif
}

int RunCli(const std::vector<std::string>& args) {
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        auto is = [&](const char* x) { return a == x; };

        if (is("--kill") || is("kill") || is("--stop") || is("stop") || is("--quit") || is("quit")) {
            std::string resp;
            if (ipc::Send("KILL", &resp))
                printf("Cronq: Killed.\n");
            else
                printf("Cronq is not running.\n");
            return 0;
        } else if (is("--toggle") || is("toggle")) {
            return Remote("TOGGLE", "Cronq: Toggled visibility.");
        } else if (is("--hide") || is("hide")) {
            return Remote("HIDE", "Cronq: Overlay hidden.");
        } else if (is("--mode")) {
            std::string cmd = "MODE";
            if (i + 1 < args.size() && args[i + 1][0] != '-') {
                std::string m = args[++i];
                if (m == "m")
                    m = "mirror";
                else if (m == "e")
                    m = "exclusive";
                cmd += " " + m;
            }
            std::string resp;
            if (!ipc::Send(cmd, &resp)) {
                fprintf(stderr, "Error: Cronq is not running.\n");
                return 1;
            }
            printf("Cronq: %s\n", Trim(resp).c_str());
            return 0;
        } else if (is("--ghost")) {
            std::string cmd = "GHOST";
            if (i + 1 < args.size() && args[i + 1][0] != '-') cmd += " " + args[++i];
            std::string resp;
            if (!ipc::Send(cmd, &resp)) {
                fprintf(stderr, "Error: Cronq is not running.\n");
                return 1;
            }
            printf("Cronq: %s\n", Trim(resp).c_str());
            return 0;
        } else if (is("--load")) {
            if (i + 1 >= args.size()) {
                fprintf(stderr, "Error: --load requires a URL argument.\n");
                return 1;
            }
            const std::string& url = args[++i];
            std::string okMsg = "Cronq: Loaded '" + url + "'.";
            return Remote("LOAD " + url, okMsg.c_str());
        } else if (is("--app")) {
            if (i + 1 >= args.size()) {
                fprintf(stderr, "Error: --app requires an app name (home, chatgpt, claude, gemini, localai, browser).\n");
                return 1;
            }
            const std::string& name = args[++i];
            std::string okMsg = "Cronq: Switched to '" + name + "'.";
            return Remote("APP " + name, okMsg.c_str());
        } else if (is("--back")) {
            return Remote("BACK", nullptr);
        } else if (is("--home")) {
            return Remote("HOME", nullptr);
        } else if (is("--reload")) {
            return Remote("RELOAD", nullptr);
        } else if (is("watch") || is("unwatch")) {
            std::wstring exe = OverlayExe();
            size_t slash = exe.find_last_of(L"\\/");
            std::wstring path = (slash == std::wstring::npos ? L"" : exe.substr(0, slash + 1)) + L"dx_targets.txt";
            std::vector<std::wstring> items;
            {
                std::wifstream in(path);
                std::wstring line;
                while (std::getline(in, line)) {
                    while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
                    if (!line.empty()) items.push_back(line);
                }
            }
            if (i + 1 >= args.size()) {
                if (is("unwatch")) {
                    fprintf(stderr, "Error: unwatch requires an executable name.\n");
                    return 1;
                }
                if (items.empty()) printf("No DX auto-attach targets.\n");
                for (const auto& t : items) printf("%s\n", Narrow(t).c_str());
                return 0;
            }
            std::wstring target = Widen(args[++i]);
            if (is("watch")) {
                bool exists = false;
                for (const auto& t : items) if (_wcsicmp(t.c_str(), target.c_str()) == 0) exists = true;
                if (!exists) items.push_back(target);
            } else {
                items.erase(std::remove_if(items.begin(), items.end(),
                                           [&](const std::wstring& s) { return _wcsicmp(s.c_str(), target.c_str()) == 0; }),
                            items.end());
            }
            std::wofstream out(path, std::ios::trunc);
            if (!out.is_open()) {
                fprintf(stderr, "Error: cannot write %s (run as Administrator).\n", Narrow(path).c_str());
                return 1;
            }
            for (const auto& t : items) out << t << L"\n";
            printf("Cronq: %s '%s'.\n", is("watch") ? "Watching" : "Unwatched", Narrow(target).c_str());
            return 0;
        } else if (is("attach")) {
            if (i + 1 >= args.size()) {
                fprintf(stderr, "Error: attach requires a PID or executable name (e.g. game.exe).\n");
                return 1;
            }
            const std::wstring target = Widen(args[++i]);
            DWORD pid = 0;
            wchar_t* endp = nullptr;
            unsigned long parsed = wcstoul(target.c_str(), &endp, 10);
            if (endp && *endp == L'\0' && parsed > 0) {
                pid = static_cast<DWORD>(parsed);
            } else {
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                if (snap != INVALID_HANDLE_VALUE) {
                    PROCESSENTRY32W pe{};
                    pe.dwSize = sizeof(pe);
                    if (Process32FirstW(snap, &pe)) {
                        do {
                            if (_wcsicmp(pe.szExeFile, target.c_str()) == 0) {
                                pid = pe.th32ProcessID;
                                break;
                            }
                        } while (Process32NextW(snap, &pe));
                    }
                    CloseHandle(snap);
                }
            }
            if (!pid) {
                fprintf(stderr, "Error: target process not found.\n");
                return 1;
            }
            std::wstring exe = OverlayExe();
            size_t slash = exe.find_last_of(L"\\/");
            std::wstring dll = (slash == std::wstring::npos ? L"" : exe.substr(0, slash + 1)) + L"cronq_dx_hook.dll";
            if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
                fprintf(stderr, "Error: cronq_dx_hook.dll not found next to cronq.exe.\n");
                return 1;
            }
#ifdef NDEBUG
            if (!license_gate::VerifyAuthenticodeSignature(dll)) {
                fprintf(stderr, "Error: cronq_dx_hook.dll signature verification failed.\n");
                return 1;
            }
#endif
            HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                      PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
            if (!proc) {
                fprintf(stderr, "Error: OpenProcess(%lu) failed (%lu).\n", pid, GetLastError());
                return 1;
            }
            BOOL isWow64 = FALSE;
            if (IsWow64Process(proc, &isWow64) && isWow64) {
                fprintf(stderr, "Error: target PID %lu is 32-bit (WoW64); cronq_dx_hook.dll requires 64-bit.\n", pid);
                CloseHandle(proc);
                return 1;
            }
            SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
            LPVOID remote = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!remote || !WriteProcessMemory(proc, remote, dll.c_str(), bytes, nullptr)) {
                fprintf(stderr, "Error: remote write failed (%lu).\n", GetLastError());
                if (remote) VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
                CloseHandle(proc);
                return 1;
            }
            auto loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
            HANDLE th = CreateRemoteThread(proc, nullptr, 0, loadLib, remote, 0, nullptr);
            if (!th) {
                fprintf(stderr, "Error: CreateRemoteThread failed (%lu).\n", GetLastError());
                VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
                CloseHandle(proc);
                return 1;
            }
            DWORD waitRes = WaitForSingleObject(th, 5000);
            DWORD modBase = 0;
            BOOL gotExit = (waitRes == WAIT_OBJECT_0) && GetExitCodeThread(th, &modBase);
            CloseHandle(th);
            VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
            CloseHandle(proc);
            if (!gotExit || modBase == 0) {
                fprintf(stderr, "Error: LoadLibraryW failed inside PID %lu (blocked by CIG/anti-cheat or missing dependency).\n", pid);
                return 1;
            }
            printf("Cronq: DX11 hook attached to PID %lu.\n", pid);
            return 0;
        } else if (is("--get-entry")) {
            return Remote("GET_TEST_ENTRY", nullptr, true);
        } else if (is("--set-entry") && i + 1 < args.size()) {
            return Remote("SET_TEST_ENTRY " + args[i + 1], nullptr);
        } else if (is("--clear-entry")) {
            return Remote("CLEAR_TEST_ENTRY", nullptr);
        } else if (is("--has-modal")) {
            return Remote("HAS_MODAL", nullptr, true);
        } else if (is("--close-modal")) {
            return Remote("CLOSE_MODAL", nullptr);
        } else if (is("--snap") || is("snap")) {
            return Remote("SNAP", nullptr);
        } else if (is("--snap-wgc") || is("snap-wgc")) {
            return Remote("SNAP_WGC", nullptr);
        } else if (is("--snap-wgc-window") || is("snap-wgc-window")) {
            return Remote("SNAP_WGC_WINDOW", nullptr);
        } else if (is("--ghost-write") || is("--ghost-writer")) {
            return Remote("GHOST_WRITE", nullptr);
        } else if (is("--paste")) {
            return Remote("PASTE", nullptr);
        } else if (is("--reset") || is("--refresh-all") || is("reset")) {
            return Remote("UNIVERSAL_RESET", "Cronq: Universal reset triggered (new state).");
        } else if (is("--reload-config")) {
            return Remote("RELOAD_CONFIG", "Cronq: Configuration reloaded.");
        } else if (is("--opacity") && i + 1 < args.size()) {
            return Remote("SET_OPACITY " + args[i + 1], nullptr);
        } else if (is("--size") && i + 2 < args.size()) {
            return Remote("SET_SIZE " + args[i + 1] + " " + args[i + 2], nullptr);
        } else if (is("--get-geometry")) {
            return Remote("GET_GEOMETRY", nullptr, true);
        } else if (is("--status") || is("status")) {
            return Remote("STATUS", nullptr, true);
        } else if (is("--fullscreen")) {
            return Remote("FULLSCREEN", nullptr);
        } else if (is("--default-size")) {
            return Remote("DEFAULT_SIZE", nullptr);
        } else if (is("update") || is("--update")) {
            bool yes = false;
            for (const std::string& o : args) yes = yes || o == "--yes" || o == "-y";
            return update::Run(yes);
        } else if (is("--version")) {
            printf("%s\n", kVersion);
            return 0;
        } else if (is("--help") || is("-h")) {
            return Help("cronq");
        }
    }
    return StartOrShow(args);
}

}  // namespace

#ifndef CRONQ_CONSOLE
bool EnforceLauncherGate(const std::vector<std::string>& args) {
#ifdef NDEBUG
    if (license_gate::IsDebuggerAttached()) {
        LogErr("AUTH", "Launch blocked (debugger detected).");
        return false;
    }
    const std::wstring hookDll = license_gate::SelfDir() + L"\\cronq_dx_hook.dll";
    if (GetFileAttributesW(hookDll.c_str()) != INVALID_FILE_ATTRIBUTES &&
        !license_gate::VerifyAuthenticodeSignature(hookDll)) {
        LogErr("AUTH", "Signature verification failed for cronq_dx_hook.dll.");
        return false;
    }
#endif
    const std::string tokPrefix = OBF_STR("--launch-token=");
    std::string token;
    for (const auto& a : args) {
        if (a.rfind(tokPrefix, 0) == 0) {
            token = a.substr(tokPrefix.size());
            break;
        }
    }
    const std::string hwid = license_gate::ComputeHwidHash();
    const int64_t nowUtc = license_gate::UnixNowUtc();
    if (!token.empty()) {
        if (license_gate::ConsumeLaunchToken(token, hwid, nowUtc)) {
            if (!license_gate::HasValidActiveSession(hwid, nowUtc, kVersion)) {
                license_gate::WriteActiveSession(hwid, nowUtc, license_gate::kActiveSessionTtlSeconds, false, "");
            }
            Log("AUTH", "Launch token verified.");
            return true;
        }
        LogErr("AUTH", "Rejected invalid/expired/replayed launch token.");
    } else if (license_gate::HasValidActiveSession(hwid, nowUtc, kVersion)) {
        return true;
    }
    const std::wstring selfDir = license_gate::SelfDir();
    const std::wstring launcher = selfDir + L"\\CronqLauncher.exe";
    if (GetFileAttributesW(launcher.c_str()) != INVALID_FILE_ATTRIBUTES) {
        ShellExecuteW(nullptr, L"open", launcher.c_str(), nullptr, selfDir.c_str(), SW_SHOWNORMAL);
        return false;
    }
    MessageBoxW(nullptr,
                L"Please launch Cronq through CronqLauncher.exe.\nDirect execution is disabled.\n\nContact Admin for keys: iamramm8@gmail.com",
                L"Cronq Launcher Required", MB_ICONINFORMATION | MB_OK);
    return false;
}
#endif

int main() {
#ifdef CRONQ_UIACCESS
    browser::SetCompositionHosting(true);
#endif
    std::vector<std::string> args = GetArgs();
    if (args.size() == 2 && args[0] == "--god-copy-worker") {
        char* end = nullptr;
        const auto handle = strtoull(args[1].c_str(), &end, 10);
        if (!handle || !end || *end) return 2;
        return god_copy::Worker(static_cast<uintptr_t>(handle));
    }

#ifdef CRONQ_CONSOLE
    SetConsoleOutputCP(CP_UTF8);
#endif

    // Kill-switch purge helper (a copy in %TEMP%): --purge <installDir> <parentPid>.
    // --purge-dry-run <installDir> only prints what would be removed.
    if (args.size() >= 2 && (args[0] == "--purge" || args[0] == "--purge-dry-run")) {
        const DWORD parent = args.size() >= 3 ? static_cast<DWORD>(strtoul(args[2].c_str(), nullptr, 10)) : 0;
        return purge::Run(Widen(args[1]), parent, args[0] == "--purge-dry-run");
    }

#ifndef CRONQ_CONSOLE
    if (!EnforceLauncherGate(args)) return ERROR_ACCESS_DENIED;
    const std::string tokPrefix = OBF_STR("--launch-token=");
    args.erase(std::remove_if(args.begin(), args.end(),
                              [&tokPrefix](const std::string& s) { return s.rfind(tokPrefix, 0) == 0; }),
               args.end());
#endif

    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--supervise") {
            std::vector<std::string> rest(args.begin() + (long)i + 1, args.end());
            return RunSupervisor(rest);
        }
        if (args[i] == "--daemon") {
            std::string resp;
            if (HasShowFlag(args) && ipc::Send("SHOW", &resp)) return 0;  // already running: just show it
            bool sec = false;
            for (const auto& x : args) if (x == "--secondary") sec = true;
            return RunDaemon(HasShowFlag(args) || sec, sec);
        }
    }
    return RunCli(args);
}
