#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "license_gate.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace {

constexpr wchar_t kServiceName[] = L"CronqSvc";

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr;
HANDLE g_wakeEvent = nullptr;
HANDLE g_logoffEvent = nullptr;

void EnableDebugPrivilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    TOKEN_PRIVILEGES tp{};
    if (LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &tp.Privileges[0].Luid)) {
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    }
    CloseHandle(tok);
}

void ReportStatus(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHintMs = 0) {
    if (!g_statusHandle) return;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exitCode;
    g_status.dwServiceSpecificExitCode = 0;
    g_status.dwWaitHint = waitHintMs;
    g_status.dwControlsAccepted =
        (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
            ? 0
            : (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE);
    static DWORD checkpoint = 1;
    g_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    SetServiceStatus(g_statusHandle, &g_status);
}

std::wstring SelfDir() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (!n || n >= 32768) return L"";
    std::wstring s(buf, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : s.substr(0, slash);
}

DWORD FindProcessInSession(const wchar_t* exeName, DWORD sessionId) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                DWORD pidSession = 0;
                if (ProcessIdToSessionId(pe.th32ProcessID, &pidSession) && pidSession == sessionId) {
                    found = pe.th32ProcessID;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

std::vector<std::wstring> LoadDxTargets(const std::wstring& path) {
    std::vector<std::wstring> out;
    std::wifstream f(path);
    if (!f.is_open()) return out;
    std::wstring line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t')) line.pop_back();
        size_t first = 0;
        while (first < line.size() && (line[first] == L' ' || line[first] == L'\t')) ++first;
        if (first < line.size() && line[first] != L'#') out.push_back(line.substr(first));
    }
    return out;
}

bool InjectDll(DWORD pid, const std::wstring& dllPath) {
    HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                              PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!proc) return false;
    BOOL isWow64 = FALSE;
    if (IsWow64Process(proc, &isWow64) && isWow64) {
        CloseHandle(proc);
        return false;
    }
    SIZE_T bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remote = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bool ok = false;
    if (remote && WriteProcessMemory(proc, remote, dllPath.c_str(), bytes, nullptr)) {
        auto loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE th = CreateRemoteThread(proc, nullptr, 0, loadLib, remote, 0, nullptr);
        if (th) {
            DWORD modBase = 0;
            if (WaitForSingleObject(th, 3000) == WAIT_OBJECT_0 && GetExitCodeThread(th, &modBase)) {
                ok = (modBase != 0);
            }
            CloseHandle(th);
        }
    }
    if (remote) VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
    CloseHandle(proc);
    return ok;
}

void WatchDxTargets(DWORD sessionId, const std::wstring& targetsPath, const std::wstring& dllPath,
                    std::set<DWORD>& injectedPids) {
    std::vector<std::wstring> targets = LoadDxTargets(targetsPath);
    if (targets.empty()) {
        injectedPids.clear();
        return;
    }
#ifdef NDEBUG
    if (!cronq::license_gate::VerifyAuthenticodeSignature(dllPath)) return;
#endif
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    std::set<DWORD> alivePids;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            alivePids.insert(pe.th32ProcessID);
            if (injectedPids.count(pe.th32ProcessID)) continue;
            DWORD pidSession = 0;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &pidSession) || pidSession != sessionId) continue;
            for (const auto& t : targets) {
                if (_wcsicmp(pe.szExeFile, t.c_str()) == 0) {
                    if (InjectDll(pe.th32ProcessID, dllPath)) {
                        injectedPids.insert(pe.th32ProcessID);
                    }
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    for (auto it = injectedPids.begin(); it != injectedPids.end();) {
        if (!alivePids.count(*it))
            it = injectedPids.erase(it);
        else
            ++it;
    }
}

std::wstring ActiveInputDesktopName() {
    HDESK hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!hDesk) return L"";
    wchar_t buf[256]{};
    DWORD needed = 0;
    std::wstring name;
    if (GetUserObjectInformationW(hDesk, UOI_NAME, buf, sizeof(buf), &needed)) {
        name.assign(buf);
    }
    CloseDesktop(hDesk);
    return name;
}

bool IsCustomAppDesktop(const std::wstring& name) {
    if (name.empty()) return false;
    return _wcsicmp(name.c_str(), L"Default") != 0 &&
           _wcsicmp(name.c_str(), L"Winlogon") != 0 &&
           _wcsicmp(name.c_str(), L"Disconnect") != 0;
}

bool LaunchUiAccessInSession(DWORD sessionId, const std::wstring& exePath, const std::wstring& args,
                             const std::wstring& workDir, const std::wstring& desktopName, HANDLE* procOut) {
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken)) return false;

    HANDLE sourceToken = userToken;
    TOKEN_LINKED_TOKEN linked{};
    DWORD retLen = 0;
    if (GetTokenInformation(userToken, TokenLinkedToken, &linked, sizeof(linked), &retLen) && linked.LinkedToken) {
        sourceToken = linked.LinkedToken;
    }

    HANDLE primaryToken = nullptr;
    BOOL dupOk = DuplicateTokenEx(sourceToken, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary,
                                  &primaryToken);
    if (linked.LinkedToken) CloseHandle(linked.LinkedToken);
    CloseHandle(userToken);
    if (!dupOk || !primaryToken) return false;

    DWORD uiAccess = 1;
    SetTokenInformation(primaryToken, TokenUIAccess, &uiAccess, sizeof(uiAccess));

    LPVOID env = nullptr;
    CreateEnvironmentBlock(&env, primaryToken, FALSE);

    std::wstring cmd = L"\"" + exePath + L"\" " + args;
    std::wstring fullDesktop = L"winsta0\\" + (desktopName.empty() ? L"default" : desktopName);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = &fullDesktop[0];

    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | DETACHED_PROCESS;
    BOOL ok = CreateProcessAsUserW(primaryToken, exePath.c_str(), &cmd[0], nullptr, nullptr, FALSE, flags, env,
                                   workDir.c_str(), &si, &pi);

    if (env) DestroyEnvironmentBlock(env);
    CloseHandle(primaryToken);
    if (!ok) return false;

    CloseHandle(pi.hThread);
    *procOut = pi.hProcess;
    return true;
}

bool IsServiceDemandStart() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return true;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_CONFIG);
    bool demand = true;
    if (svc) {
        DWORD needed = 0;
        QueryServiceConfigW(svc, nullptr, 0, &needed);
        if (needed > 0 && needed <= 65536) {
            std::vector<BYTE> buf(needed);
            auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
            if (QueryServiceConfigW(svc, cfg, needed, &needed)) {
                demand = (cfg->dwStartType == SERVICE_DEMAND_START);
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return demand;
}

bool IsDxHookDisabled(const std::wstring& dir) {
    std::wstring flag = dir + L"\\dx_hook_disabled.flag";
    DWORD attr = GetFileAttributesW(flag.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

DWORD WINAPI ServiceCtrlHandler(DWORD ctrl, DWORD eventType, LPVOID, LPVOID) {
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 3000);
            if (g_stopEvent) SetEvent(g_stopEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            if (eventType == WTS_SESSION_LOGOFF && g_logoffEvent) {
                SetEvent(g_logoffEvent);
            } else if ((eventType == WTS_SESSION_LOGON || eventType == WTS_SESSION_UNLOCK) && g_wakeEvent) {
                SetEvent(g_wakeEvent);
            }
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void RunWatchdog() {
    const std::wstring dir = SelfDir();
    const std::wstring exePath = dir + L"\\cronqw.exe";
    const std::wstring targetsPath = dir + L"\\dx_targets.txt";
    const std::wstring dllPath = dir + L"\\cronq_dx_hook.dll";
    const std::string hwid = cronq::license_gate::ComputeHwidHash();

    std::set<DWORD> injectedPids;
    HANDLE secProc = nullptr;
    std::wstring secDesktop;
    auto stopSecondary = [&] {
        if (secProc) {
            TerminateProcess(secProc, 0);
            CloseHandle(secProc);
            secProc = nullptr;
        }
        secDesktop.clear();
    };

    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        if (g_logoffEvent && WaitForSingleObject(g_logoffEvent, 0) == WAIT_OBJECT_0) {
            cronq::license_gate::ClearActiveSession(dir);
            stopSecondary();
            injectedPids.clear();
            if (IsServiceDemandStart()) break;
        }
        if (!cronq::license_gate::HasValidActiveSession(hwid, cronq::license_gate::UnixNowUtc(), "", dir)) {
            stopSecondary();
            injectedPids.clear();
            HANDLE waits[3] = {g_stopEvent, g_wakeEvent, g_logoffEvent};
            DWORD nw = g_logoffEvent ? 3 : 2;
            DWORD res = WaitForMultipleObjects(nw, waits, FALSE, 2000);
            if (res == WAIT_OBJECT_0) break;
            if (res == WAIT_OBJECT_0 + 2) {
                cronq::license_gate::ClearActiveSession(dir);
                if (IsServiceDemandStart()) break;
            }
            continue;
        }
        DWORD sessionId = WTSGetActiveConsoleSessionId();
        if (sessionId == 0xFFFFFFFF) {
            stopSecondary();
            injectedPids.clear();
            HANDLE waits[3] = {g_stopEvent, g_wakeEvent, g_logoffEvent};
            DWORD nw = g_logoffEvent ? 3 : 2;
            DWORD res = WaitForMultipleObjects(nw, waits, FALSE, 2000);
            if (res == WAIT_OBJECT_0) break;
            if (res == WAIT_OBJECT_0 + 2) {
                cronq::license_gate::ClearActiveSession(dir);
                if (IsServiceDemandStart()) break;
            }
            continue;
        }

        HANDLE hProc = nullptr;
        DWORD existingPid = FindProcessInSession(L"cronqw.exe", sessionId);
        if (existingPid != 0) {
            hProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, existingPid);
        } else {
            if (!LaunchUiAccessInSession(sessionId, exePath, L"--supervise", dir, L"default", &hProc)) {
                HANDLE waits[2] = {g_stopEvent, g_wakeEvent};
                WaitForMultipleObjects(2, waits, FALSE, 2000);
                continue;
            }
        }

        if (!hProc) {
            WaitForSingleObject(g_stopEvent, 500);
            continue;
        }

        bool stopped = false;
        while (true) {
            HANDLE waits[3] = {g_stopEvent, hProc, g_logoffEvent};
            DWORD nw = g_logoffEvent ? 3 : 2;
            DWORD w = WaitForMultipleObjects(nw, waits, FALSE, 1000);
            if (w == WAIT_OBJECT_0) {
                stopped = true;
                break;
            }
            if (w == WAIT_OBJECT_0 + 2) {
                cronq::license_gate::ClearActiveSession(dir);
                stopSecondary();
                injectedPids.clear();
                if (IsServiceDemandStart()) {
                    stopped = true;
                    break;
                }
                break;
            }
            if (w == WAIT_OBJECT_0 + 1) break;

            if (IsDxHookDisabled(dir)) {
                injectedPids.clear();
            } else {
                WatchDxTargets(sessionId, targetsPath, dllPath, injectedPids);
            }

            std::wstring desk = ActiveInputDesktopName();
            if (!cronq::license_gate::HasValidActiveSession(hwid, cronq::license_gate::UnixNowUtc(), "", dir)) {
                stopSecondary();
                break;
            }
            if (IsCustomAppDesktop(desk)) {
                if (!secProc || _wcsicmp(secDesktop.c_str(), desk.c_str()) != 0 ||
                    WaitForSingleObject(secProc, 0) == WAIT_OBJECT_0) {
                    stopSecondary();
                    if (LaunchUiAccessInSession(sessionId, exePath, L"--daemon --secondary", dir, desk, &secProc)) {
                        secDesktop = desk;
                    }
                }
            } else if (secProc) {
                stopSecondary();
            }
        }

        if (stopped) {
            stopSecondary();
            CloseHandle(hProc);
            break;
        }

        DWORD exitCode = 1;
        GetExitCodeProcess(hProc, &exitCode);
        CloseHandle(hProc);

        if (exitCode == 0) {
            stopSecondary();
            ResetEvent(g_wakeEvent);
            HANDLE idleWaits[2] = {g_stopEvent, g_wakeEvent};
            while (WaitForMultipleObjects(2, idleWaits, FALSE, 3000) == WAIT_TIMEOUT) {
                if (FindProcessInSession(L"cronqw.exe", sessionId) != 0) break;
            }
        } else {
            WaitForSingleObject(g_stopEvent, 500);
        }
    }
    stopSecondary();
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) return;

    EnableDebugPrivilege();
    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 3000);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_logoffEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_stopEvent || !g_wakeEvent || !g_logoffEvent) {
        if (g_stopEvent) CloseHandle(g_stopEvent);
        if (g_wakeEvent) CloseHandle(g_wakeEvent);
        if (g_logoffEvent) CloseHandle(g_logoffEvent);
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }

    ReportStatus(SERVICE_RUNNING);
    RunWatchdog();

    CloseHandle(g_stopEvent);
    CloseHandle(g_wakeEvent);
    CloseHandle(g_logoffEvent);
    g_stopEvent = nullptr;
    g_wakeEvent = nullptr;
    g_logoffEvent = nullptr;
    ReportStatus(SERVICE_STOPPED);
}

}  // namespace

int wmain() {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kServiceName), ServiceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        if (GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            std::fwprintf(stderr, L"CronqSvc must be started by the Windows Service Control Manager.\n");
            return 0;
        }
        return 1;
    }
    return 0;
}
