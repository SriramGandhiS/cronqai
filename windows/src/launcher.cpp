#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "jsonlite.h"
#include "license_gate.h"
#include "obf_str.h"
#include "version.h"
#include "webview2_include.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wintrust.lib")

using Microsoft::WRL::ComPtr;

namespace {

namespace lg = cronq::license_gate;

constexpr wchar_t kClassName[] = L"CronqLauncherWnd";
constexpr UINT WM_LAUNCHER_JSON = WM_APP + 201;

struct SystemInfo {
    double totalRamGb = 0.0;
    double freeRamGb = 0.0;
    DWORD cpuCores = 0;
    bool lowEndRecommended = false;
    bool webView2Installed = false;
    bool isAdmin = false;
    bool svcRunning = false;
    std::string svcStartType = "Missing";
    std::wstring existingDir;
    std::wstring lastInstalledTime;
};

HWND g_hwnd = nullptr;
HMODULE g_loader = nullptr;
ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_webview;
SystemInfo g_sys{};
std::atomic<bool> g_busy{false};
std::atomic<bool> g_shuttingDown{false};
std::atomic<int> g_activeWorkers{0};
bool g_justUpdated = false;
ULONGLONG g_startTick = 0;
std::mutex g_stateMu;
std::string g_hwid;
lg::Manifest g_manifest{};
bool g_manifestFetched = false;
int64_t g_lastServerUtc = 0;
lg::GateResult g_gate{};
std::string g_lastOverrideHash;

void SpawnWorker(std::function<void()> fn) {
    if (g_shuttingDown.load()) return;
    g_activeWorkers.fetch_add(1);
    std::thread([f = std::move(fn)]() {
        struct Guard {
            ~Guard() { g_activeWorkers.fetch_sub(1); }
        } guard;
        if (!g_shuttingDown.load()) f();
    }).detach();
}

template <typename Interface, typename... Args>
class Handler : public Interface {
    std::atomic<ULONG> ref_{1};
    std::function<HRESULT(Args...)> fn_;
public:
    explicit Handler(std::function<HRESULT(Args...)> fn) : fn_(std::move(fn)) {}
    virtual ~Handler() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(Interface)) {
            *ppv = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Args... args) override { return fn_(args...); }
};

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], n, nullptr, nullptr);
    return out;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') {}
        else if (c < 0x20) {}
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

void SendJsonToUi(const std::string& json) {
    if (g_shuttingDown.load() || !g_hwnd) return;
    auto* p = new std::wstring(Widen(json));
    if (!PostMessageW(g_hwnd, WM_LAUNCHER_JSON, 0, reinterpret_cast<LPARAM>(p))) {
        delete p;
    }
}

std::wstring LauncherDataDir() {
    if (lg::IsPortableMode()) return lg::PortableDataDir();
    wchar_t localApp[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    std::wstring dir = std::wstring(localApp) + L"\\cronq";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring LauncherLogPath() {
    return LauncherDataDir() + L"\\launcher.log";
}

void AppendLauncherLog(const std::wstring& msg) {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "[%02d:%02d:%02d] ", t.wHour, t.wMinute, t.wSecond);
    std::string line = std::string(prefix) + Narrow(msg) + "\n";
    static std::mutex logMu;
    std::lock_guard<std::mutex> lk(logMu);
    std::ofstream out(LauncherLogPath(), std::ios::app | std::ios::binary);
    if (out.is_open()) {
        out.write(line.data(), static_cast<std::streamsize>(line.size()));
        out.flush();
    }
}

void PostLog(const std::wstring& msg) {
    AppendLauncherLog(msg);
    SendJsonToUi("{\"type\":\"log\",\"text\":\"" + JsonEscape(Narrow(msg)) + "\"}");
}

void PostProgress(int pct, const std::wstring& step) {
    ULONGLONG el = g_startTick ? (GetTickCount64() - g_startTick) / 1000 : 0;
    ULONGLONG rem = (pct > 5 && pct < 100) ? ((el * (100 - pct)) / pct) : 0;
    char eBuf[32], rBuf[32];
    snprintf(eBuf, sizeof(eBuf), "%02llu:%02llu", el / 60, el % 60);
    if (pct > 5 && pct < 100) snprintf(rBuf, sizeof(rBuf), "~%02llu:%02llu", rem / 60, rem % 60);
    else if (pct >= 100) snprintf(rBuf, sizeof(rBuf), "00:00");
    else snprintf(rBuf, sizeof(rBuf), "calculating...");

    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"type\":\"prog\",\"pct\":%d,\"step\":\"%s\",\"elapsed\":\"%s\",\"eta\":\"%s\"}",
             pct, JsonEscape(Narrow(step)).c_str(), eBuf, rBuf);
    SendJsonToUi(buf);
}

std::wstring SelfExePath() { return lg::SelfExePath(); }
std::wstring SelfDir() { return lg::SelfDir(); }

int CompareSemver(const std::string& aRaw, const std::string& bRaw) {
    return lg::CompareSemver(aRaw, bRaw);
}

bool FilesAreEqual(const std::wstring& a, const std::wstring& b) {
    std::ifstream fa(a, std::ios::binary | std::ios::ate);
    std::ifstream fb(b, std::ios::binary | std::ios::ate);
    if (!fa.is_open() || !fb.is_open()) return false;
    if (fa.tellg() != fb.tellg()) return false;
    fa.seekg(0); fb.seekg(0);
    char ba[16384], bb[16384];
    while (fa && fb) {
        fa.read(ba, sizeof(ba));
        fb.read(bb, sizeof(bb));
        auto na = fa.gcount(), nb = fb.gcount();
        if (na != nb) return false;
        if (na > 0 && memcmp(ba, bb, static_cast<size_t>(na)) != 0) return false;
    }
    return true;
}

bool FileExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool CheckAdmin() {
    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    if (AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                 0, 0, 0, 0, 0, 0, &admins)) {
        CheckTokenMembership(nullptr, admins, &admin);
        FreeSid(admins);
    }
    return admin != FALSE;
}

bool CheckWebView2() {
    const wchar_t* keys[] = {
        L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
        L"SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}"
    };
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        for (const wchar_t* sub : keys) {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(root, sub, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
                wchar_t pv[128]{};
                DWORD sz = sizeof(pv), type = 0;
                bool ok = (RegQueryValueExW(hk, L"pv", nullptr, &type, reinterpret_cast<LPBYTE>(pv), &sz) == ERROR_SUCCESS &&
                           pv[0] != L'\0' && wcscmp(pv, L"0.0.0.0") != 0);
                RegCloseKey(hk);
                if (ok) return true;
            }
        }
    }
    return false;
}

bool CheckCronqSvcRunning() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"CronqSvc", SERVICE_QUERY_STATUS);
    bool running = false;
    if (svc) {
        SERVICE_STATUS ss{};
        if (QueryServiceStatus(svc, &ss)) running = (ss.dwCurrentState == SERVICE_RUNNING);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return running;
}

std::string CheckCronqSvcStartType() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return "Missing";
    SC_HANDLE svc = OpenServiceW(scm, L"CronqSvc", SERVICE_QUERY_CONFIG);
    std::string result = "Missing";
    if (svc) {
        DWORD needed = 0;
        QueryServiceConfigW(svc, nullptr, 0, &needed);
        if (needed > 0 && needed <= 65536) {
            std::vector<BYTE> buf(needed);
            auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
            if (QueryServiceConfigW(svc, cfg, needed, &needed)) {
                if (cfg->dwStartType == SERVICE_AUTO_START) result = "Automatic";
                else if (cfg->dwStartType == SERVICE_DEMAND_START) result = "Manual";
                else if (cfg->dwStartType == SERVICE_DISABLED) result = "Disabled";
                else result = "Other";
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return result;
}

void RemoveAutoStartEntries() {
    const wchar_t* runPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(root, runPath, 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
            RegDeleteValueW(hk, L"Cronq");
            RegDeleteValueW(hk, L"CronqLauncher");
            RegCloseKey(hk);
        }
    }
    wchar_t appData[MAX_PATH]{}, progData[MAX_PATH]{};
    GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    GetEnvironmentVariableW(L"ProgramData", progData, MAX_PATH);
    std::vector<std::wstring> dirs;
    if (appData[0]) dirs.push_back(std::wstring(appData) + L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup");
    if (progData[0]) dirs.push_back(std::wstring(progData) + L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup");
    for (const auto& d : dirs) {
        for (const wchar_t* lnk : {L"\\Cronq.lnk", L"\\CronqLauncher.lnk", L"\\SRIRAMGANDHI'S TOOLKIT.lnk"}) {
            DeleteFileW((d + lnk).c_str());
        }
    }
}

bool ApplyAutoStartPolicy(bool autoStart) {
    if (lg::IsPortableMode()) return true;
    bool svcOk = true;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE svc = OpenServiceW(scm, L"CronqSvc", SERVICE_CHANGE_CONFIG);
        if (svc) {
            DWORD mode = autoStart ? SERVICE_AUTO_START : SERVICE_DEMAND_START;
            if (!ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, mode, SERVICE_NO_CHANGE,
                                      nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
                PostLog(L"[AUTOSTART] WARN: ChangeServiceConfigW failed (err=" + std::to_wstring(GetLastError()) + L").");
                svcOk = false;
            } else {
                PostLog(std::wstring(L"[AUTOSTART] CronqSvc StartupType set to ") + (autoStart ? L"Automatic." : L"Manual."));
            }
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    if (!autoStart) {
        RemoveAutoStartEntries();
        PostLog(L"[AUTOSTART] Disabled — removed Run registry entries and Startup shortcuts.");
    }
    return svcOk;
}

void ApplyDxHookFlag(const std::wstring& installDir, const std::string& dxHookMode) {
    if (lg::IsPortableMode() || installDir.empty() || !DirExists(installDir)) return;
    std::wstring flagPath = installDir + L"\\dx_hook_disabled.flag";
    if (dxHookMode == "off") {
        std::ofstream f(flagPath, std::ios::trunc | std::ios::binary);
        if (f.is_open()) f << "off\n";
    } else {
        DeleteFileW(flagPath.c_str());
    }
}

std::wstring FormatFileTimeStr(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return L"Not installed";
    SYSTEMTIME utc{}, loc{};
    FileTimeToSystemTime(&fad.ftLastWriteTime, &utc);
    SystemTimeToTzSpecificLocalTime(nullptr, &utc, &loc);
    wchar_t buf[64];
    swprintf_s(buf, L"%04d-%02d-%02d %02d:%02d", loc.wYear, loc.wMonth, loc.wDay, loc.wHour, loc.wMinute);
    return buf;
}

void ProbeSystem() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        g_sys.totalRamGb = static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
        g_sys.freeRamGb = static_cast<double>(ms.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0);
    }
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    g_sys.cpuCores = si.dwNumberOfProcessors;
    g_sys.lowEndRecommended = (g_sys.totalRamGb <= 8.5 || g_sys.cpuCores <= 4);
    g_sys.webView2Installed = CheckWebView2();
    g_sys.isAdmin = CheckAdmin();
    g_sys.svcRunning = CheckCronqSvcRunning();
    g_sys.svcStartType = lg::IsPortableMode() ? "Portable" : CheckCronqSvcStartType();

    if (lg::IsPortableMode()) {
        g_sys.existingDir = SelfDir();
        g_sys.lastInstalledTime = FormatFileTimeStr(SelfDir() + L"\\cronqw.exe");
    } else if (FileExists(L"C:\\Program Files\\Cronq\\cronqw.exe")) {
        g_sys.existingDir = L"C:\\Program Files\\Cronq";
        g_sys.lastInstalledTime = FormatFileTimeStr(L"C:\\Program Files\\Cronq\\cronqw.exe");
    } else {
        wchar_t localApp[MAX_PATH]{};
        GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
        std::wstring oldDir = std::wstring(localApp) + L"\\Programs\\Cronq";
        if (FileExists(oldDir + L"\\cronqw.exe")) {
            g_sys.existingDir = oldDir;
            g_sys.lastInstalledTime = FormatFileTimeStr(oldDir + L"\\cronqw.exe");
        } else {
            g_sys.existingDir.clear();
            g_sys.lastInstalledTime = L"Not installed yet";
        }
    }
}

void SendSysInfo() {
    ProbeSystem();
    if (g_hwid.empty()) g_hwid = lg::ComputeHwidHash();
    const bool portable = lg::IsPortableMode();
    std::string out = "{\"type\":\"sys\",\"totalRamGb\":";
    char num[64];
    snprintf(num, sizeof(num), "%.1f,\"freeRamGb\":%.1f,\"cpuCores\":%lu",
             g_sys.totalRamGb, g_sys.freeRamGb, static_cast<unsigned long>(g_sys.cpuCores));
    out += num;
    out += std::string(",\"lowEnd\":") + (g_sys.lowEndRecommended ? "true" : "false") +
           ",\"webView2\":" + (g_sys.webView2Installed ? "true" : "false") +
           ",\"isAdmin\":" + (g_sys.isAdmin ? "true" : "false") +
           ",\"svcRunning\":" + (g_sys.svcRunning ? "true" : "false") +
           ",\"svcStartType\":\"" + JsonEscape(g_sys.svcStartType) +
           "\",\"portable\":" + (portable ? "true" : "false") +
           ",\"hwid\":\"" + JsonEscape(g_hwid) +
           "\",\"existingDir\":\"" + JsonEscape(Narrow(g_sys.existingDir)) +
           "\",\"lastInstalled\":\"" + JsonEscape(Narrow(g_sys.lastInstalledTime)) +
           "\",\"launcherVersion\":\"" + JsonEscape(CRONQ_VERSION) +
           "\",\"justUpdated\":" + (g_justUpdated ? "true" : "false") + "}";
    SendJsonToUi(out);
}

DWORD RunProcessWait(const std::wstring& exe, const std::wstring& args) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        return GetLastError();
    }
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

std::string Base64Encode(const std::string& in) {
    static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        unsigned n = static_cast<unsigned char>(in[i]) << 16;
        if (i + 1 < in.size()) n |= static_cast<unsigned char>(in[i + 1]) << 8;
        if (i + 2 < in.size()) n |= static_cast<unsigned char>(in[i + 2]);
        out.push_back(kTab[(n >> 18) & 63]);
        out.push_back(kTab[(n >> 12) & 63]);
        out.push_back((i + 1 < in.size()) ? kTab[(n >> 6) & 63] : '=');
        out.push_back((i + 2 < in.size()) ? kTab[n & 63] : '=');
    }
    return out;
}

DWORD RunPowerShell(const std::wstring& script) {
    std::string bytes(reinterpret_cast<const char*>(script.data()), script.size() * sizeof(wchar_t));
    std::wstring b64 = Widen(Base64Encode(bytes));
    return RunProcessWait(L"powershell.exe", L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " + b64);
}

std::wstring PsQuote(const std::wstring& s) {
    std::wstring out = L"'";
    for (wchar_t c : s) {
        if (c == L'\'') out += L"''";
        else out.push_back(c);
    }
    out.push_back(L'\'');
    return out;
}

void AppendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool ParseHex4(const std::string& s, size_t pos, unsigned* out) {
    if (pos + 4 > s.size()) return false;
    unsigned v = 0;
    for (int i = 0; i < 4; ++i) {
        char c = s[pos + i];
        int d = (c >= '0' && c <= '9') ? (c - '0')
              : (c >= 'a' && c <= 'f') ? (c - 'a' + 10)
              : (c >= 'A' && c <= 'F') ? (c - 'A' + 10) : -1;
        if (d < 0) return false;
        v = (v << 4) | static_cast<unsigned>(d);
    }
    *out = v;
    return true;
}

bool ExtractJsonString(const std::string& body, const std::string& key, size_t startPos, std::string* out) {
    if (!out) return false;
    std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle, startPos);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\r' || body[pos] == '\n')) ++pos;
    if (pos >= body.size() || body[pos] != ':') return false;
    ++pos;
    while (pos < body.size() && (body[pos] == ' ' || body[pos] == '\t' || body[pos] == '\r' || body[pos] == '\n')) ++pos;
    if (pos >= body.size() || body[pos] != '"') return false;
    ++pos;
    std::string val;
    while (pos < body.size()) {
        char c = body[pos++];
        if (c == '"') {
            *out = val;
            return true;
        }
        if (c == '\\' && pos < body.size()) {
            char e = body[pos++];
            if (e == '"' || e == '\\' || e == '/') val.push_back(e);
            else if (e == 'n') val.push_back('\n');
            else if (e == 'r') {}
            else if (e == 't') val.push_back('\t');
            else if (e == 'u') {
                unsigned cp = 0;
                if (ParseHex4(body, pos, &cp)) {
                    pos += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= body.size() && body[pos] == '\\' && body[pos + 1] == 'u') {
                        unsigned lo = 0;
                        if (ParseHex4(body, pos + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            pos += 6;
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                    }
                    AppendUtf8(val, cp);
                }
            }
        } else {
            val.push_back(c);
        }
    }
    return false;
}

struct GitCommitInfo {
    bool ok = false;
    bool isRelease = false;
    bool fromManifest = false;
    std::string tag;
    std::string sha;
    std::string date;
    std::string message;
    std::string zipUrl;
    std::string assetDigest;
};

std::string ReleaseKey(const GitCommitInfo& info) {
    if (!info.isRelease) return info.sha;
    return info.tag + "|" + info.assetDigest;
}

GitCommitInfo ParseGitHubCommitJson(const std::string& body) {
    GitCommitInfo info;
    if (body.empty()) return info;
    std::string fullSha;
    if (ExtractJsonString(body, "sha", 0, &fullSha) && !fullSha.empty()) {
        info.sha = fullSha.substr(0, std::min<size_t>(7, fullSha.size()));
    }
    size_t commitPos = body.find("\"commit\"");
    if (commitPos == std::string::npos) commitPos = 0;
    ExtractJsonString(body, "date", commitPos, &info.date);
    ExtractJsonString(body, "message", commitPos, &info.message);
    if (info.date.empty()) info.date = "Unknown";
    if (info.message.empty()) info.message = "(No commit message)";
    info.tag = info.sha;
    info.isRelease = false;
    info.ok = (!info.sha.empty() || info.date != "Unknown");
    return info;
}

GitCommitInfo ParseGitHubReleaseJson(const std::string& body, bool wantPortable = lg::IsPortableMode()) {
    GitCommitInfo info;
    if (body.empty()) return info;
    ExtractJsonString(body, "tag_name", 0, &info.tag);
    ExtractJsonString(body, "published_at", 0, &info.date);
    ExtractJsonString(body, "body", 0, &info.message);
    if (info.message.empty()) ExtractJsonString(body, "name", 0, &info.message);
    size_t assetsPos = body.find("\"assets\"");
    if (assetsPos != std::string::npos) {
        size_t searchPos = assetsPos;
        while (searchPos < body.size()) {
            size_t found = body.find("\"browser_download_url\"", searchPos);
            if (found == std::string::npos) break;
            std::string url;
            if (ExtractJsonString(body, "browser_download_url", found, &url)) {
                size_t q = url.find('?');
                std::string check = (q == std::string::npos) ? url : url.substr(0, q);
                std::string low = check;
                std::transform(low.begin(), low.end(), low.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                bool isZip = (low.size() >= 4 && low.compare(low.size() - 4, 4, ".zip") == 0);
                size_t slash = low.find_last_of('/');
                std::string fname = (slash == std::string::npos) ? low : low.substr(slash + 1);
                bool isPortableAsset = (fname.find("portable") != std::string::npos);
                if (isZip && (wantPortable ? isPortableAsset : !isPortableAsset)) {
                    info.zipUrl = url;
                    size_t objStart = body.rfind('{', found);
                    if (objStart == std::string::npos) objStart = assetsPos;
                    ExtractJsonString(body, "digest", objStart, &info.assetDigest);
                    break;
                }
            }
            searchPos = found + 22;
        }
    }
    if (info.date.empty()) info.date = "Unknown";
    if (info.message.empty()) info.message = "Release " + info.tag;
    info.sha = info.tag;
    info.isRelease = !info.tag.empty();
    info.ok = info.isRelease;
    return info;
}

bool HttpGetToBuffer(const std::wstring& fullUrl, std::string* outBody, DWORD* outStatus, std::string* outDateHeader = nullptr) {
    if (outBody) outBody->clear();
    if (outStatus) *outStatus = 0;
    if (outDateHeader) outDateHeader->clear();
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{}, extra[1024]{};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(fullUrl.c_str(), 0, 0, &uc)) return false;

    std::wstring reqPath = std::wstring(path) + std::wstring(extra);
    HINTERNET ses = WinHttpOpen(L"CronqLauncher/1.0.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof(tls));
    WinHttpSetTimeouts(ses, 5000, 5000, 10000, 15000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (con) {
        DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(con, L"GET", reqPath.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (req) {
            WinHttpAddRequestHeaders(req, L"User-Agent: CronqLauncher/1.0.0\r\nAccept: application/vnd.github+json, application/json\r\nCache-Control: no-cache\r\n", -1L, WINHTTP_ADDREQ_FLAG_ADD);
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, sz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                if (outStatus) *outStatus = status;
                if (outDateHeader) {
                    wchar_t dateBuf[128]{};
                    DWORD dsz = sizeof(dateBuf);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_DATE, WINHTTP_HEADER_NAME_BY_INDEX,
                                            dateBuf, &dsz, WINHTTP_NO_HEADER_INDEX)) {
                        *outDateHeader = Narrow(dateBuf);
                    }
                }
                if (status == 200 && outBody) {
                    DWORD avail = 0;
                    char buf[8192];
                    while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                        DWORD r = 0;
                        if (!WinHttpReadData(req, buf, (avail < sizeof(buf)) ? avail : static_cast<DWORD>(sizeof(buf)), &r) || r == 0)
                            break;
                        outBody->append(buf, r);
                        if (outBody->size() > 262144) break;
                    }
                    ok = !outBody->empty();
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

bool CurlGetToBuffer(const std::wstring& fullUrl, std::string* outBody, DWORD* outStatus, std::string* outDateHeader) {
    if (outBody) outBody->clear();
    if (outStatus) *outStatus = 0;
    if (outDateHeader) outDateHeader->clear();
    wchar_t sysDir[MAX_PATH]{};
    UINT sn = GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring curlExe = (sn > 0 ? std::wstring(sysDir) : L"C:\\Windows\\System32") + L"\\curl.exe";
    if (!FileExists(curlExe)) return false;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return false;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"\"" + curlExe + L"\" -sSL --connect-timeout 6 --max-time 15 -A CronqLauncher/1.2.1 -D - \"" + fullUrl + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    PROCESS_INFORMATION pi{};
    BOOL started = CreateProcessW(curlExe.c_str(), &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWrite);
    if (!started) {
        CloseHandle(hRead);
        return false;
    }

    std::string raw;
    char buf[4096];
    DWORD readBytes = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
        raw.append(buf, readBytes);
        if (raw.size() > 524288) break;
    }
    CloseHandle(hRead);
    WaitForSingleObject(pi.hProcess, 16000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    // Parse final HTTP response block (skip intermediate 30x redirect headers).
    size_t pos = 0;
    size_t lastHeaderStart = std::string::npos;
    size_t bodyStart = std::string::npos;
    while (pos < raw.size()) {
        if (raw.compare(pos, 5, "HTTP/") != 0) break;
        size_t sep = raw.find("\r\n\r\n", pos);
        size_t sepLen = 4;
        if (sep == std::string::npos) {
            sep = raw.find("\n\n", pos);
            sepLen = 2;
        }
        if (sep == std::string::npos) break;
        lastHeaderStart = pos;
        bodyStart = sep + sepLen;
        pos = bodyStart;
    }
    if (lastHeaderStart == std::string::npos || bodyStart == std::string::npos) return false;

    std::string hdrs = raw.substr(lastHeaderStart, bodyStart - lastHeaderStart);
    size_t sp = hdrs.find(' ');
    DWORD status = (sp != std::string::npos) ? static_cast<DWORD>(strtoul(hdrs.c_str() + sp + 1, nullptr, 10)) : 0;
    if (outStatus) *outStatus = status;

    if (outDateHeader) {
        size_t dp = hdrs.find("\r\nDate:");
        size_t off = 7;
        if (dp == std::string::npos) { dp = hdrs.find("\nDate:"); off = 6; }
        if (dp == std::string::npos) { dp = hdrs.find("\r\ndate:"); off = 7; }
        if (dp == std::string::npos) { dp = hdrs.find("\ndate:"); off = 6; }
        if (dp != std::string::npos) {
            size_t vs = dp + off;
            while (vs < hdrs.size() && (hdrs[vs] == ' ' || hdrs[vs] == '\t')) ++vs;
            size_t ve = hdrs.find_first_of("\r\n", vs);
            *outDateHeader = (ve == std::string::npos) ? hdrs.substr(vs) : hdrs.substr(vs, ve - vs);
        }
    }
    if (status == 200 && outBody) {
        *outBody = raw.substr(bodyStart);
        return !outBody->empty();
    }
    return false;
}

bool CurlDownloadFile(const std::wstring& fullUrl, const std::wstring& outFile, size_t* outBytes) {
    wchar_t sysDir[MAX_PATH]{};
    UINT sn = GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring curlExe = (sn > 0 ? std::wstring(sysDir) : L"C:\\Windows\\System32") + L"\\curl.exe";
    if (!FileExists(curlExe)) return false;
    std::wstring cmd = L"\"" + curlExe + L"\" -sSLf --connect-timeout 8 --max-time 90 -A CronqLauncher/1.2.1 -o \"" + outFile + L"\" \"" + fullUrl + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(curlExe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 95000);
    DWORD rc = 1;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (rc != 0) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(outFile.c_str(), GetFileExInfoStandard, &fad)) return false;
    size_t sz = static_cast<size_t>((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
    if (outBytes) *outBytes = sz;
    return sz > 0;
}

bool DownloadHttpsUrl(const std::wstring& fullUrl, const std::wstring& outFile, size_t* outBytes = nullptr) {
    if (outBytes) *outBytes = 0;
    if (CurlDownloadFile(fullUrl, outFile, outBytes)) return true;
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, path[2048]{}, extra[1024]{};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(fullUrl.c_str(), 0, 0, &uc)) return false;

    std::wstring reqPath = std::wstring(path) + std::wstring(extra);
    HINTERNET ses = WinHttpOpen(L"CronqLauncher/1.0.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof(tls));
    WinHttpSetTimeouts(ses, 8000, 8000, 15000, 60000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (con) {
        DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(con, L"GET", reqPath.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (req) {
            WinHttpAddRequestHeaders(req, L"User-Agent: CronqLauncher/1.0.0\r\n", -1L, WINHTTP_ADDREQ_FLAG_ADD);
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, sz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                if (status == 200) {
                    std::ofstream out(outFile, std::ios::binary | std::ios::trunc);
                    if (out.is_open()) {
                        DWORD avail = 0;
                        size_t total = 0;
                        char buf[16384];
                        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                            DWORD readBytes = 0;
                            if (!WinHttpReadData(req, buf, (avail < sizeof(buf)) ? avail : static_cast<DWORD>(sizeof(buf)), &readBytes) || readBytes == 0)
                                break;
                            out.write(buf, readBytes);
                            total += readBytes;
                        }
                        out.close();
                        if (outBytes) *outBytes = total;
                        ok = (total > 0);
                    }
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

GitCommitInfo FetchLatestGitHubCommit() {
    std::string body, dateHdr;
    DWORD status = 0;
    const std::wstring url = OBF_WSTR(L"https://api.github.com/repos/SriramGandhiS/cronqai/commits/main");
    if (HttpGetToBuffer(url, &body, &status, &dateHdr) && status == 200) {
        PostLog(L"[UPDATE] commits/main HTTP " + std::to_wstring(status) + L" Date=" + Widen(dateHdr));
        return ParseGitHubCommitJson(body);
    }
    PostLog(L"[UPDATE] commits/main HTTP " + std::to_wstring(status));
    return {};
}

GitCommitInfo ParseGitHubReleaseListJson(const std::string& body) {
    if (body.empty()) return {};
    size_t i = 0;
    while (i < body.size() && body[i] != '[') ++i;
    if (i >= body.size()) return {};
    ++i;
    auto isDraftObj = [](const std::string& obj) {
        size_t p = obj.find("\"draft\"");
        if (p == std::string::npos) return false;
        p = obj.find(':', p + 7);
        if (p == std::string::npos) return false;
        ++p;
        while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == '\r' || obj[p] == '\n')) ++p;
        return obj.compare(p, 4, "true") == 0;
    };
    while (i < body.size()) {
        while (i < body.size() && body[i] != '{' && body[i] != ']') ++i;
        if (i >= body.size() || body[i] == ']') break;
        size_t start = i;
        int depth = 0;
        bool inStr = false;
        while (i < body.size()) {
            char c = body[i++];
            if (inStr) {
                if (c == '\\' && i < body.size()) ++i;
                else if (c == '"') inStr = false;
            } else {
                if (c == '"') inStr = true;
                else if (c == '{') ++depth;
                else if (c == '}') {
                    --depth;
                    if (depth == 0) break;
                }
            }
        }
        std::string obj = body.substr(start, i - start);
        if (isDraftObj(obj)) continue;
        GitCommitInfo cand = ParseGitHubReleaseJson(obj);
        if (cand.ok && !cand.zipUrl.empty()) return cand;
    }
    return {};
}

std::wstring ConfigIniPath();

std::string ReadUpdateChannel() {
    wchar_t buf[32]{};
    GetPrivateProfileStringW(L"Launcher", L"update_channel", L"stable", buf, 32, ConfigIniPath().c_str());
    return (_wcsicmp(buf, L"beta") == 0) ? "beta" : "stable";
}

GitCommitInfo FetchLatestGitInfo() {
    const std::string channel = ReadUpdateChannel();
    const int64_t tNow = lg::UnixNowUtc();
    const std::wstring manifestUrl = OBF_WSTR(L"https://github.com/SriramGandhiS/cronqai/releases/latest/download/manifest.json?t=") + std::to_wstring(tNow);
    std::string mBody, dateHdr;
    DWORD mStatus = 0;
    bool gotManifest = CurlGetToBuffer(manifestUrl, &mBody, &mStatus, &dateHdr);
    if (!gotManifest && mStatus == 0) {
        gotManifest = HttpGetToBuffer(manifestUrl, &mBody, &mStatus, &dateHdr);
    }
    if (!gotManifest && mStatus == 0) {
        const std::wstring rawUrl = OBF_WSTR(L"https://raw.githubusercontent.com/SriramGandhiS/cronqai/main/windows/manifest.json?t=") + std::to_wstring(tNow);
        gotManifest = HttpGetToBuffer(rawUrl, &mBody, &mStatus, &dateHdr);
    }
    int64_t srvUtc = 0;
    if (!dateHdr.empty()) lg::ParseHttpDateUtc(dateHdr, &srvUtc);
    PostLog(L"[MANIFEST] GET manifest.json -> HTTP " + std::to_wstring(mStatus) +
            L" | Date: " + Widen(dateHdr.empty() ? "none" : dateHdr) +
            L" | channel=" + Widen(channel) +
            L" | local=" + Widen(CRONQ_VERSION));

    GitCommitInfo manifestRel;
    if (gotManifest && mStatus == 200) {
        lg::Manifest parsed;
        if (lg::ParseManifestJson(mBody, &parsed)) {
            {
                std::lock_guard<std::mutex> lk(g_stateMu);
                g_manifest = parsed;
                g_manifestFetched = true;
                if (srvUtc > 0) g_lastServerUtc = srvUtc;
            }
            const bool portable = lg::IsPortableMode();
            manifestRel.ok = true;
            manifestRel.isRelease = true;
            manifestRel.fromManifest = true;
            manifestRel.tag = parsed.latestVersion;
            manifestRel.sha = parsed.latestVersion;
            manifestRel.date = dateHdr.empty() ? parsed.latestVersion : dateHdr;
            manifestRel.message = parsed.globalLock ? parsed.lockMessage : ("Latest release " + parsed.latestVersion);
            manifestRel.zipUrl = (portable && !parsed.portableDownloadUrl.empty()) ? parsed.portableDownloadUrl : parsed.downloadUrl;
            manifestRel.assetDigest = (portable && !parsed.portableSha256.empty()) ? ("sha256:" + parsed.portableSha256)
                                                                            : (parsed.sha256.empty() ? "" : ("sha256:" + parsed.sha256));
            PostLog(L"[MANIFEST] Parsed remote=" + Widen(parsed.latestVersion) +
                    L" min=" + Widen(parsed.minVersion) +
                    OBF_WSTR(L" global_lock=") + (parsed.globalLock ? L"true" : L"false"));
            if (channel != "beta") return manifestRel;
        } else {
            {
                std::lock_guard<std::mutex> lk(g_stateMu);
                g_manifestFetched = false;
                g_manifest = lg::Manifest{};
                g_manifest.overrideHashes.clear();
            }
            PostLog(L"[MANIFEST] ERROR: JSON parse failed; falling back to releases/latest API.");
        }
    } else {
        std::lock_guard<std::mutex> lk(g_stateMu);
        g_manifestFetched = false;
        g_manifest = lg::Manifest{};
        g_manifest.overrideHashes.clear();
        if (srvUtc > 0) g_lastServerUtc = srvUtc;
    }

    if (channel == "beta") {
        std::string bBody, bDate;
        DWORD bStatus = 0;
        const std::wstring betaUrl = OBF_WSTR(L"https://api.github.com/repos/SriramGandhiS/cronqai/releases?per_page=10");
        if (HttpGetToBuffer(betaUrl, &bBody, &bStatus, &bDate) && bStatus == 200) {
            if (!bDate.empty()) {
                int64_t bUtc = 0;
                if (lg::ParseHttpDateUtc(bDate, &bUtc)) {
                    std::lock_guard<std::mutex> lk(g_stateMu);
                    g_lastServerUtc = bUtc;
                }
            }
            PostLog(L"[UPDATE] releases(beta) HTTP " + std::to_wstring(bStatus));
            GitCommitInfo betaRel = ParseGitHubReleaseListJson(bBody);
            if (betaRel.ok && (!manifestRel.ok || CompareSemver(manifestRel.tag, betaRel.tag) < 0)) {
                return betaRel;
            }
        } else {
            PostLog(L"[UPDATE] releases(beta) HTTP " + std::to_wstring(bStatus));
        }
        if (manifestRel.ok) return manifestRel;
    }

    std::string body, rDate;
    DWORD status = 0;
    const std::wstring latestUrl = OBF_WSTR(L"https://api.github.com/repos/SriramGandhiS/cronqai/releases/latest");
    if (HttpGetToBuffer(latestUrl, &body, &status, &rDate) && status == 200) {
        if (!rDate.empty()) {
            int64_t rUtc = 0;
            if (lg::ParseHttpDateUtc(rDate, &rUtc)) {
                std::lock_guard<std::mutex> lk(g_stateMu);
                g_lastServerUtc = rUtc;
            }
        }
        PostLog(L"[UPDATE] releases/latest HTTP " + std::to_wstring(status) + L" Date=" + Widen(rDate.empty() ? "none" : rDate));
        GitCommitInfo rel = ParseGitHubReleaseJson(body);
        if (rel.ok) return rel;
    } else {
        PostLog(L"[UPDATE] releases/latest HTTP " + std::to_wstring(status) + L" Date=" + Widen(rDate.empty() ? "none" : rDate));
    }
    return FetchLatestGitHubCommit();
}

std::wstring LastCommitPath() {
    return LauncherDataDir() + L"\\last_commit.txt";
}

std::wstring LastReleasePath() {
    return LauncherDataDir() + L"\\last_release.txt";
}

std::string ReadTrimmedFile(const std::wstring& path) {
    std::ifstream f(path);
    std::string s;
    if (f.is_open()) std::getline(f, s);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

void WriteTrimmedFile(const std::wstring& path, const std::string& val) {
    if (val.empty()) return;
    std::ofstream f(path, std::ios::trunc);
    if (f.is_open()) f << val << "\n";
}

std::string ReadStoredCommitSha() { return ReadTrimmedFile(LastCommitPath()); }
void WriteStoredCommitSha(const std::string& sha) { WriteTrimmedFile(LastCommitPath(), sha); }
std::string ReadStoredReleaseTag() { return ReadTrimmedFile(LastReleasePath()); }
void WriteStoredReleaseTag(const std::string& tag) { WriteTrimmedFile(LastReleasePath(), tag); }

std::string FormatFileTimeUtcIso(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return {};
    SYSTEMTIME utc{};
    FileTimeToSystemTime(&fad.ftLastWriteTime, &utc);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
             utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
    return buf;
}

bool IsUpdateAvailable(const std::wstring& existingDir, const GitCommitInfo& latest) {
    if (existingDir.empty() || !latest.ok) return false;
    if (latest.isRelease && !latest.tag.empty()) {
        std::string stored = ReadStoredReleaseTag();
        std::string remoteKey = ReleaseKey(latest);
        if (!stored.empty()) {
            size_t p1 = stored.find('|');
            if (p1 != std::string::npos) {
                size_t p2 = stored.find('|', p1 + 1);
                std::string normStored = (p2 == std::string::npos) ? stored : stored.substr(0, p2);
                return normStored != remoteKey;
            }
            return CompareSemver(stored, latest.tag) < 0;
        }
        return CompareSemver(CRONQ_VERSION, latest.tag) < 0;
    } else {
        std::string stored = ReadStoredCommitSha();
        if (!stored.empty() && !latest.sha.empty()) return stored != latest.sha;
    }
    std::string installedUtc = FormatFileTimeUtcIso(existingDir + L"\\cronqw.exe");
    if (installedUtc.size() >= 19 && latest.date.size() >= 19) {
        return latest.date.substr(0, 19) > installedUtc.substr(0, 19);
    }
    return false;
}

void SendGitCommitToUi(const GitCommitInfo& info, bool updateAvailable) {
    std::string label = info.isRelease ? (info.tag + " · " + info.date) : info.date;
    SendJsonToUi("{\"type\":\"gitInfo\",\"text\":\"" + JsonEscape(label) +
                 "\",\"tag\":\"" + JsonEscape(info.tag) +
                 "\",\"sha\":\"" + JsonEscape(info.isRelease ? "" : info.sha) +
                 "\",\"message\":\"" + JsonEscape(info.message) +
                 "\",\"updateAvailable\":" + (updateAvailable ? "true" : "false") + "}");
}

bool IsAllowedHttpUrl(const std::wstring& url) {
    auto startsWithNoCase = [&](const wchar_t* prefix) {
        size_t len = wcslen(prefix);
        return url.size() >= len && _wcsnicmp(url.c_str(), prefix, len) == 0;
    };
    return startsWithNoCase(L"https://") || startsWithNoCase(L"http://");
}

void OpenExternalUrl(const std::wstring& url) {
    if (!IsAllowedHttpUrl(url)) {
        PostLog(L"ERROR: Refused unsupported URL scheme: " + url);
        SendJsonToUi("{\"type\":\"urlResult\",\"ok\":false,\"url\":\"" + JsonEscape(Narrow(url)) + "\"}");
        return;
    }
    HINSTANCE res = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    INT_PTR code = reinterpret_cast<INT_PTR>(res);
    if (code <= 32) {
        DWORD fb = RunProcessWait(L"rundll32.exe", L"url.dll,FileProtocolHandler \"" + url + L"\"");
        if (fb != 0) {
            PostLog(L"ERROR: Could not open URL (ShellExecute=" + std::to_wstring(code) + L", fallback=" + std::to_wstring(fb) + L"): " + url);
            SendJsonToUi("{\"type\":\"urlResult\",\"ok\":false,\"url\":\"" + JsonEscape(Narrow(url)) + "\"}");
            return;
        }
    }
    PostLog(L"Opened: " + url);
    SendJsonToUi("{\"type\":\"urlResult\",\"ok\":true,\"url\":\"" + JsonEscape(Narrow(url)) + "\"}");
}

std::string SanitizeKey(const std::string& raw, const char* fallback) {
    for (unsigned char c : raw) {
        if (c >= 'A' && c <= 'Z') return std::string(1, static_cast<char>(c - 'A' + 'a'));
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return std::string(1, static_cast<char>(c));
    }
    return fallback;
}

std::string NormalizeOpacity(const std::string& raw) {
    if (raw.empty()) return "1.00";
    char* end = nullptr;
    double v = strtod(raw.c_str(), &end);
    if (!end || end == raw.c_str() || !std::isfinite(v)) return "1.00";
    if (v < 0.20) v = 0.20;
    if (v > 1.00) v = 1.00;
    char buf[16];
    snprintf(buf, sizeof(buf), "%.2f", v);
    return buf;
}

bool DownloadFile(const std::wstring& host, const std::wstring& path, const std::wstring& outFile) {
    return DownloadHttpsUrl(L"https://" + host + path, outFile);
}

std::wstring FindBinariesDirRecursive(const std::wstring& rootDir) {
    if (FileExists(rootDir + L"\\cronqw_uia.exe") || FileExists(rootDir + L"\\cronqw.exe")) return rootDir;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((rootDir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring found;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            std::wstring sub = rootDir + L"\\" + fd.cFileName;
            if (FileExists(sub + L"\\cronqw_uia.exe") || FileExists(sub + L"\\cronqw.exe")) {
                found = sub;
                break;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

bool DownloadAndExtractRelease(const GitCommitInfo& rel, std::wstring* outExtractedDir) {
    if (!rel.isRelease || rel.zipUrl.empty()) return false;
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring zipPath = std::wstring(tmp) + L"cronqai-release.zip";
    std::wstring exDir = std::wstring(tmp) + L"cronqai_rel";
    size_t dlBytes = 0;
    PostLog(L"[UPDATE] Downloading " + Widen(rel.tag) + L" from " + Widen(rel.zipUrl));
    if (!DownloadHttpsUrl(Widen(rel.zipUrl), zipPath, &dlBytes)) {
        PostLog(L"[UPDATE] ERROR: Failed downloading release archive.");
        return false;
    }
    std::string actualSha = lg::Sha256FileHex(zipPath);
    std::string expectedSha = rel.assetDigest;
    if (expectedSha.rfind("sha256:", 0) == 0) expectedSha = expectedSha.substr(7);
    expectedSha = lg::ToLowerHex(expectedSha);
    PostLog(L"[UPDATE] Asset=" + zipPath + L" bytes=" + std::to_wstring(dlBytes) +
            L" sha256=" + Widen(actualSha));
    if (rel.fromManifest && expectedSha.empty()) {
        PostLog(L"[UPDATE] ERROR: manifest.json release missing required sha256 digest.");
        DeleteFileW(zipPath.c_str());
        return false;
    }
    if (!expectedSha.empty() && !lg::ConstantTimeEquals(actualSha, expectedSha)) {
        PostLog(L"[UPDATE] ERROR: SHA-256 mismatch! expected=" + Widen(expectedSha) + L" actual=" + Widen(actualSha));
        DeleteFileW(zipPath.c_str());
        return false;
    }
    PostLog(expectedSha.empty() ? L"[UPDATE] WARN: No expected SHA-256 published; proceeding with extract."
                                : L"[UPDATE] SHA-256 verified OK.");
    DWORD psRc = RunPowerShell(
        L"$ErrorActionPreference = 'Stop'; "
        L"Remove-Item " + PsQuote(exDir) + L" -Recurse -Force -ErrorAction SilentlyContinue; "
        L"Expand-Archive -Path " + PsQuote(zipPath) + L" -DestinationPath " + PsQuote(exDir) + L" -Force");
    if (psRc != 0) {
        PostLog(L"ERROR: Failed extracting release archive (code " + std::to_wstring(psRc) + L").");
        DeleteFileW(zipPath.c_str());
        return false;
    }
    std::wstring binDir = FindBinariesDirRecursive(exDir);
    if (binDir.empty()) {
        PostLog(L"ERROR: Release zip did not contain cronqw_uia.exe / cronqw.exe.");
        return false;
    }
    if (outExtractedDir) *outExtractedDir = binDir;
    return true;
}

std::wstring FindSourceDir() {
    std::wstring self = SelfDir();
    if (FileExists(self + L"\\cronqw_uia.exe")) return self;
    if (FileExists(self + L"\\..\\dist\\cronqw_uia.exe")) return self + L"\\..\\dist";
    if (FileExists(self + L"\\..\\..\\dist\\cronqw_uia.exe")) return self + L"\\..\\..\\dist";
    return self;
}

void CopyDirFiles(const std::wstring& srcDir, const std::wstring& dstDir) {
    CreateDirectoryW(dstDir.c_str(), nullptr);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((srcDir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring s = srcDir + L"\\" + fd.cFileName;
        std::wstring d = dstDir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) CopyDirFiles(s, d);
        else CopyFileW(s.c_str(), d.c_str(), FALSE);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::wstring ConfigIniPath() {
    if (lg::IsPortableMode()) return lg::PortableDataDir() + L"\\config.ini";
    wchar_t appData[MAX_PATH]{};
    GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    std::wstring cfgDir = std::wstring(appData) + L"\\cronq";
    CreateDirectoryW(cfgDir.c_str(), nullptr);
    return cfgDir + L"\\config.ini";
}

std::wstring DxTargetsPath(const std::wstring& installDir) {
    if (lg::IsPortableMode()) return lg::PortableDataDir() + L"\\dx_targets.txt";
    return installDir + L"\\dx_targets.txt";
}

std::string GateCodeName(lg::GateCode c) {
    switch (c) {
        case lg::GateCode::Allowed: return "allowed";
        case lg::GateCode::NeedKey: return "need_key";
        case lg::GateCode::Expired: return "expired";
        case lg::GateCode::Revoked: return "revoked";
        case lg::GateCode::GlobalLock: return OBF_STR("global_lock");
        case lg::GateCode::MinVersion: return "min_version";
        case lg::GateCode::NetworkError: return "network_error";
        case lg::GateCode::ClockError: return "clock_error";
    }
    return "need_key";
}

void SendGateStateToUi(const lg::GateResult& res) {
    std::string out = "{\"type\":\"gateState\",\"allowed\":" + std::string(res.allowed ? "true" : "false") +
                      ",\"code\":\"" + GateCodeName(res.code) +
                      "\",\"override\":" + (res.usedOverride ? "true" : "false") +
                      ",\"offlineGrace\":" + (res.usedOfflineGrace ? "true" : "false") +
                      ",\"adminHwid\":" + (res.isAdminHwid ? "true" : "false") +
                      ",\"expiresUtc\":" + std::to_string(res.expiresUtc) +
                      ",\"message\":\"" + JsonEscape(res.message) +
                      "\",\"hwid\":\"" + JsonEscape(g_hwid) + "\"}";
    SendJsonToUi(out);
}

lg::GateResult RunLicenseEvaluation(const std::string& inputKey) {
    if (g_shuttingDown.load()) return {};
    if (g_hwid.empty()) g_hwid = lg::ComputeHwidHash();
    lg::Manifest mf;
    bool mfFetched = false;
    int64_t nowUtc = lg::UnixNowUtc();
    std::string cachedOvHash;
    {
        std::lock_guard<std::mutex> lk(g_stateMu);
        mf = g_manifest;
        mfFetched = g_manifestFetched;
        if (g_lastServerUtc > 0) nowUtc = g_lastServerUtc;
        cachedOvHash = g_lastOverrideHash;
    }
    const std::string normIn = inputKey.empty() ? std::string() : lg::NormalizeInput(inputKey);
    const std::string inHash = normIn.empty() ? std::string() : lg::Sha256Hex(normIn);
    const std::vector<std::string> emptyOv;
    const auto& activeOv = mfFetched ? mf.overrideHashes : emptyOv;

    lg::LicenseRecord stored{};
    lg::LoadLicense(&stored);
    bool shouldSave = false;
    lg::LicenseRecord toSave{};
    lg::GateResult res;
    if (!inHash.empty() && lg::MatchesOverrideHash(inHash, activeOv)) {
        {
            std::lock_guard<std::mutex> lk(g_stateMu);
            g_lastOverrideHash = inHash;
        }
        res.code = lg::GateCode::Allowed;
        res.allowed = true;
        res.usedOverride = true;
        res.expiresUtc = nowUtc + lg::kTrialSeconds;
        res.message = "Master override accepted.";
    } else if (inputKey.empty() && !cachedOvHash.empty() && lg::MatchesOverrideHash(cachedOvHash, activeOv)) {
        res.code = lg::GateCode::Allowed;
        res.allowed = true;
        res.usedOverride = true;
        res.expiresUtc = nowUtc + lg::kTrialSeconds;
        res.message = "Master override accepted.";
    } else {
        res = lg::EvaluateGate(mf, mfFetched, CRONQ_VERSION, g_hwid, inputKey, nowUtc, stored, &shouldSave, &toSave);
    }
    if (res.allowed) {
        // Never mutate license.dat or config.ini on Master Override.
        if (shouldSave && !res.usedOverride) {
            if (!lg::SaveLicense(toSave)) PostLog(L"[LICENSE] WARN: Could not persist DPAPI license.dat.");
        }
        int64_t ttl = lg::kActiveSessionTtlSeconds;
        if (!res.usedOverride && !res.isAdminHwid && res.expiresUtc > 0) {
            ttl = std::min<int64_t>(lg::kActiveSessionTtlSeconds, std::max<int64_t>(0, res.expiresUtc - nowUtc));
        }
        if (ttl > 0) lg::WriteActiveSession(g_hwid, nowUtc, ttl, res.usedOverride, mf.minVersion);
    } else if (res.code == lg::GateCode::GlobalLock || res.code == lg::GateCode::MinVersion ||
               res.code == lg::GateCode::Revoked || res.code == lg::GateCode::Expired ||
               res.code == lg::GateCode::ClockError) {
        lg::ClearActiveSession();
    }
    {
        std::lock_guard<std::mutex> lk(g_stateMu);
        g_gate = res;
    }
    PostLog(L"[LICENSE] state=" + Widen(GateCodeName(res.code)) +
            L" allowed=" + (res.allowed ? L"true" : L"false") +
            L" override=" + (res.usedOverride ? L"true" : L"false") +
            L" msg=" + Widen(res.message));
    SendGateStateToUi(res);
    return res;
}

bool CopyTextToClipboard(const std::wstring& text) {
    if (!OpenClipboard(g_hwnd)) return false;
    bool ok = false;
    if (EmptyClipboard()) {
        size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hMem) {
            void* p = GlobalLock(hMem);
            if (p) {
                memcpy(p, text.c_str(), bytes);
                GlobalUnlock(hMem);
                if (SetClipboardData(CF_UNICODETEXT, hMem)) ok = true;
                else GlobalFree(hMem);
            } else GlobalFree(hMem);
        }
    }
    CloseClipboard();
    return ok;
}

std::string ReadIniStr(const wchar_t* sec, const wchar_t* key, const wchar_t* defVal, const std::wstring& path) {
    wchar_t buf[256]{};
    GetPrivateProfileStringW(sec, key, defVal, buf, 256, path.c_str());
    return Narrow(buf);
}

void SendCurrentConfig(const std::wstring& installDir) {
    std::wstring cfg = ConfigIniPath();
    std::string wStr = ReadIniStr(L"General", L"width", L"360", cfg);
    bool lowEnd = (wStr == "340");
    std::string corner = ReadIniStr(L"General", L"corner", L"bottom-left", cfg);
    std::string opacity = ReadIniStr(L"General", L"opacity", L"1.0", cfg);
    std::string mode = ReadIniStr(L"Appearance", L"mode", L"0", cfg);
    std::string keyMode = ReadIniStr(L"General", L"default_key_mode", L"mirror", cfg);
    std::string speed = ReadIniStr(L"GhostTiming", L"speed", L"0", cfg);
    std::string hkT = ReadIniStr(L"Hotkeys", L"toggle_key", L"c", cfg);
    std::string hkM = ReadIniStr(L"Hotkeys", L"mode_key", L"m", cfg);
    std::string hkG = ReadIniStr(L"Hotkeys", L"ghost_key", L"g", cfg);
    std::string hkP = ReadIniStr(L"Hotkeys", L"snap_key", L"p", cfg);
    std::string hkW = ReadIniStr(L"Hotkeys", L"ghost_writer_key", L"w", cfg);
    std::string hkS = ReadIniStr(L"Hotkeys", L"shield_clipboard_keys", L"true", cfg);
    std::string autoStartStr = ReadIniStr(L"Launcher", L"auto_start", L"false", cfg);
    std::string autoLaunchStr = ReadIniStr(L"Launcher", L"auto_launch", L"false", cfg);
    std::string updateChannel = ReadIniStr(L"Launcher", L"update_channel", L"stable", cfg);
    updateChannel = (_stricmp(updateChannel.c_str(), "beta") == 0) ? "beta" : "stable";
    const bool portable = lg::IsPortableMode();
    std::string dxHookMode = ReadIniStr(L"Launcher", L"dx_hook_mode", portable ? L"off" : L"auto", cfg);
    dxHookMode = (_stricmp(dxHookMode.c_str(), "off") == 0) ? "off" : (portable ? "off" : "auto");
    bool autoStart = (!portable && (_stricmp(autoStartStr.c_str(), "true") == 0 || autoStartStr == "1"));
    bool autoLaunch = (_stricmp(autoLaunchStr.c_str(), "true") == 0 || autoLaunchStr == "1");

    std::string dxTargets;
    std::ifstream tf(DxTargetsPath(installDir));
    if (tf.is_open()) {
        std::string line;
        while (std::getline(tf, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) {
                if (!dxTargets.empty()) dxTargets += ", ";
                dxTargets += line;
            }
        }
    }
    std::string out = std::string("{\"type\":\"cfg\",\"lowEnd\":") + (lowEnd ? "true" : "false") +
                      ",\"opacity\":\"" + JsonEscape(NormalizeOpacity(opacity)) +
                      "\",\"corner\":\"" + JsonEscape(corner) +
                      "\",\"mode\":\"" + JsonEscape(mode) +
                      "\",\"keyMode\":\"" + JsonEscape(keyMode) +
                      "\",\"speed\":\"" + JsonEscape(speed) +
                      "\",\"dxTargets\":\"" + JsonEscape(dxTargets) +
                      "\",\"hkToggle\":\"" + JsonEscape(SanitizeKey(hkT, "c")) +
                      "\",\"hkMode\":\"" + JsonEscape(SanitizeKey(hkM, "m")) +
                      "\",\"hkGhost\":\"" + JsonEscape(SanitizeKey(hkG, "g")) +
                      "\",\"hkSnap\":\"" + JsonEscape(SanitizeKey(hkP, "p")) +
                      "\",\"hkWriter\":\"" + JsonEscape(SanitizeKey(hkW, "w")) +
                      "\",\"hkShield\":" + ((hkS == "false" || hkS == "0") ? "false" : "true") +
                      ",\"autoStart\":" + (autoStart ? "true" : "false") +
                      ",\"autoLaunch\":" + (autoLaunch ? "true" : "false") +
                      ",\"updateChannel\":\"" + JsonEscape(updateChannel) +
                      "\",\"dxHookMode\":\"" + JsonEscape(dxHookMode) + "\"}";
    SendJsonToUi(out);
}

bool ApplyLauncherConfig(bool lowEnd, const std::string& opacity, const std::string& corner, const std::string& mode,
                         const std::string& keyMode, const std::string& speed, const std::wstring& installDir,
                         const std::string& dxTargets, const std::string& hkT, const std::string& hkM,
                         const std::string& hkG, const std::string& hkP, const std::string& hkW, bool hkShield,
                         bool autoStart = false, bool autoLaunch = false,
                         const std::string& updateChannel = "stable", const std::string& dxHookMode = "") {
    std::wstring cfg = ConfigIniPath();
    const bool portable = lg::IsPortableMode();
    std::string prevAutoStr = ReadIniStr(L"Launcher", L"auto_start", L"false", cfg);
    bool prevAuto = (_stricmp(prevAutoStr.c_str(), "true") == 0 || prevAutoStr == "1");
    bool effAutoStart = portable ? false : autoStart;
    std::string normChannel = (_stricmp(updateChannel.c_str(), "beta") == 0) ? "beta" : "stable";
    std::string normHook = dxHookMode.empty() ? (portable ? "off" : "auto")
                                              : ((_stricmp(dxHookMode.c_str(), "off") == 0) ? "off" : "auto");
    bool ok = true;
    auto put = [&](const wchar_t* sec, const wchar_t* key, const std::wstring& val) {
        if (!WritePrivateProfileStringW(sec, key, val.c_str(), cfg.c_str())) ok = false;
    };
    put(L"General", L"width", lowEnd ? L"340" : L"360");
    put(L"General", L"height", lowEnd ? L"560" : L"640");
    put(L"General", L"opacity", Widen(NormalizeOpacity(opacity)));
    put(L"General", L"corner", Widen(corner.empty() ? "bottom-left" : corner));
    put(L"General", L"default_key_mode", Widen(keyMode.empty() ? "mirror" : keyMode));
    put(L"Appearance", L"mode", Widen(mode.empty() ? "0" : mode));
    put(L"Privacy", L"hide_from_capture", L"true");
    put(L"Snap", L"snap_keep_count", lowEnd ? L"10" : L"20");
    put(L"GhostTiming", L"speed", Widen(speed.empty() ? "0" : speed));
    put(L"Hotkeys", L"toggle_key", Widen(SanitizeKey(hkT, "c")));
    put(L"Hotkeys", L"mode_key", Widen(SanitizeKey(hkM, "m")));
    put(L"Hotkeys", L"ghost_key", Widen(SanitizeKey(hkG, "g")));
    put(L"Hotkeys", L"snap_key", Widen(SanitizeKey(hkP, "p")));
    put(L"Hotkeys", L"ghost_writer_key", Widen(SanitizeKey(hkW, "w")));
    put(L"Hotkeys", L"shield_clipboard_keys", hkShield ? L"true" : L"false");
    put(L"Launcher", L"auto_start", effAutoStart ? L"true" : L"false");
    put(L"Launcher", L"auto_launch", autoLaunch ? L"true" : L"false");
    put(L"Launcher", L"update_channel", Widen(normChannel));
    put(L"Launcher", L"dx_hook_mode", Widen(normHook));

    std::ofstream t(DxTargetsPath(installDir), std::ios::trunc);
    if (t.is_open()) {
        size_t start = 0;
        while (start < dxTargets.size()) {
            size_t comma = dxTargets.find(',', start);
            std::string item = (comma == std::string::npos) ? dxTargets.substr(start) : dxTargets.substr(start, comma - start);
            while (!item.empty() && item.front() == ' ') item.erase(item.begin());
            while (!item.empty() && item.back() == ' ') item.pop_back();
            if (!item.empty()) t << item << "\n";
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    ApplyDxHookFlag(installDir, normHook);
    if (!portable && prevAuto != effAutoStart) {
        ApplyAutoStartPolicy(effAutoStart);
    }
    if (!ok) PostLog(L"ERROR: Failed writing one or more fields to " + cfg);
    if (FileExists(installDir + L"\\cronq.exe")) {
        DWORD rc = RunProcessWait(installDir + L"\\cronq.exe", L"--reload-config");
        if (rc != 0) PostLog(L"Note: cronq.exe --reload-config returned code " + std::to_wstring(rc) + L" (overlay may not be running yet).");
    }
    return ok;
}

void ApplyInstallDefaultsPreservingUser(bool lowEnd, const std::wstring& installDir, bool autoStartOverride) {
    std::wstring cfg = ConfigIniPath();
    std::string dxTargets;
    std::ifstream tf(DxTargetsPath(installDir));
    if (tf.is_open()) {
        std::string line;
        while (std::getline(tf, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) {
                if (!dxTargets.empty()) dxTargets += ", ";
                dxTargets += line;
            }
        }
    }
    std::string hkS = ReadIniStr(L"Hotkeys", L"shield_clipboard_keys", L"true", cfg);
    std::string alS = ReadIniStr(L"Launcher", L"auto_launch", L"false", cfg);
    std::string chS = ReadIniStr(L"Launcher", L"update_channel", L"stable", cfg);
    std::string dhS = ReadIniStr(L"Launcher", L"dx_hook_mode", lg::IsPortableMode() ? L"off" : L"auto", cfg);
    ApplyLauncherConfig(
        lowEnd,
        ReadIniStr(L"General", L"opacity", L"1.0", cfg),
        ReadIniStr(L"General", L"corner", L"bottom-left", cfg),
        ReadIniStr(L"Appearance", L"mode", L"0", cfg),
        ReadIniStr(L"General", L"default_key_mode", L"mirror", cfg),
        ReadIniStr(L"GhostTiming", L"speed", L"0", cfg),
        installDir,
        dxTargets,
        ReadIniStr(L"Hotkeys", L"toggle_key", L"c", cfg),
        ReadIniStr(L"Hotkeys", L"mode_key", L"m", cfg),
        ReadIniStr(L"Hotkeys", L"ghost_key", L"g", cfg),
        ReadIniStr(L"Hotkeys", L"snap_key", L"p", cfg),
        ReadIniStr(L"Hotkeys", L"ghost_writer_key", L"w", cfg),
        !(hkS == "false" || hkS == "0"),
        autoStartOverride,
        (_stricmp(alS.c_str(), "true") == 0 || alS == "1"),
        chS,
        dhS);
}

bool IsProcessRunningByName(const wchar_t* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool SafeReplaceFile(const std::wstring& src, const std::wstring& dst, DWORD* errOut) {
    if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
    DWORD firstErr = GetLastError();
    std::wstring backup = dst + L".old";
    DeleteFileW(backup.c_str());
    if (MoveFileExW(dst.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            MoveFileExW(backup.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            return true;
        }
        DWORD copyErr = GetLastError();
        MoveFileExW(backup.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (errOut) *errOut = copyErr;
        return false;
    }
    if (errOut) *errOut = firstErr;
    return false;
}

void RunInstallWorker(std::wstring installDir, bool autoStart, bool useUiAccess, bool lowEnd, bool shortcuts) {
    PostProgress(8, L"[1/7] Stopping CronqSvc & running overlay cleanly...");
    PostLog(L"Installing to: " + installDir);
    RunPowerShell(L"Stop-Service -Name 'CronqSvc' -Force -ErrorAction SilentlyContinue; "
                  L"Remove-ItemProperty -Path 'HKCU:\\Software\\Microsoft\\Windows\\CurrentVersion\\Run' -Name 'Cronq' -ErrorAction SilentlyContinue; "
                  L"Unregister-ScheduledTask -TaskName 'Cronq' -Confirm:$false -ErrorAction SilentlyContinue");
    if (FileExists(installDir + L"\\cronq.exe")) {
        DWORD krc = RunProcessWait(installDir + L"\\cronq.exe", L"kill");
        PostLog(L"Sent IPC kill to running overlay (exit=" + std::to_wstring(krc) + L").");
    }
    for (int i = 0; i < 10 && (IsProcessRunningByName(L"cronqw.exe") || IsProcessRunningByName(L"cronqsvc.exe")); ++i) {
        Sleep(400);
    }
    if (IsProcessRunningByName(L"cronqw.exe") || IsProcessRunningByName(L"cronqsvc.exe")) {
        RunPowerShell(L"taskkill /F /IM cronqsvc.exe 2>$null; taskkill /F /IM cronqw.exe 2>$null; taskkill /F /IM llama-server.exe 2>$null");
        Sleep(600);
    }

    PostProgress(22, L"[2/7] Verifying Microsoft Edge WebView2 Runtime...");
    if (!CheckWebView2()) {
        PostLog(L"WebView2 missing — installing silently...");
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring wv = std::wstring(tmp) + L"MicrosoftEdgeWebview2Setup.exe";
        if (DownloadFile(L"go.microsoft.com", L"/fwlink/p/?LinkId=2124703", wv)) {
            RunProcessWait(wv, L"/silent /install");
        }
    } else {
        PostLog(L"WebView2 Runtime ready.");
    }

    PostProgress(38, L"[3/7] Preparing binaries & UI assets...");
    std::wstring srcDir = FindSourceDir();
    GitCommitInfo downloadedRel;
    if (!FileExists(srcDir + L"\\cronqw_uia.exe") && !FileExists(srcDir + L"\\cronqw.exe")) {
        PostProgress(34, L"[3/7] Downloading latest GitHub Release assets...");
        GitCommitInfo rel = FetchLatestGitInfo();
        std::wstring extractedDir;
        if (!rel.isRelease || rel.zipUrl.empty() || !DownloadAndExtractRelease(rel, &extractedDir)) {
            std::wstring errMsg = L"Local binaries not found beside CronqLauncher.exe and no GitHub Release .zip could be downloaded from https://github.com/SriramGandhiS/cronqai/releases.";
            PostLog(L"ERROR: " + errMsg);
            PostProgress(100, L"Release download failed.");
            SendJsonToUi("{\"type\":\"installError\",\"text\":\"" + JsonEscape(Narrow(errMsg)) + "\"}");
            SendJsonToUi("{\"type\":\"done\"}");
            g_busy.store(false);
            return;
        }
        srcDir = extractedDir;
        downloadedRel = rel;
        PostLog(L"Using downloaded release " + Widen(rel.tag) + L" from " + srcDir);
    }
    CreateDirectoryW(installDir.c_str(), nullptr);
    std::wstring overlaySrc = (useUiAccess && FileExists(srcDir + L"\\cronqw_uia.exe"))
                                  ? (srcDir + L"\\cronqw_uia.exe")
                                  : (srcDir + L"\\cronqw.exe");
    DWORD copyErr = 0;
    bool okMain = SafeReplaceFile(overlaySrc, installDir + L"\\cronqw.exe", &copyErr);
    if (!okMain) {
        std::wstring errMsg = L"Failed to copy " + overlaySrc + L" -> " + installDir + L"\\cronqw.exe (Win32 err=" + std::to_wstring(copyErr) + L").";
        PostLog(L"ERROR: " + errMsg);
        PostProgress(100, L"Install failed (err=" + std::to_wstring(copyErr) + L").");
        SendJsonToUi("{\"type\":\"installError\",\"text\":\"" + JsonEscape(Narrow(errMsg)) + "\"}");
        SendJsonToUi("{\"type\":\"done\"}");
        g_busy.store(false);
        return;
    }
    DWORD e = 0;
    if (!SafeReplaceFile(srcDir + L"\\cronq.exe", installDir + L"\\cronq.exe", &e))
        PostLog(L"WARN: Could not replace cronq.exe (err=" + std::to_wstring(e) + L").");
    if (!SafeReplaceFile(srcDir + L"\\cronqsvc.exe", installDir + L"\\cronqsvc.exe", &e))
        PostLog(L"WARN: Could not replace cronqsvc.exe (err=" + std::to_wstring(e) + L").");
    if (!SafeReplaceFile(srcDir + L"\\cronq_dx_hook.dll", installDir + L"\\cronq_dx_hook.dll", &e))
        PostLog(L"WARN: Could not replace cronq_dx_hook.dll (err=" + std::to_wstring(e) + L").");
    if (!SafeReplaceFile(srcDir + L"\\WebView2Loader.dll", installDir + L"\\WebView2Loader.dll", &e))
        PostLog(L"WARN: Could not replace WebView2Loader.dll (err=" + std::to_wstring(e) + L").");
    std::wstring launcherSrc = FileExists(srcDir + L"\\CronqLauncher.exe") ? (srcDir + L"\\CronqLauncher.exe") : SelfExePath();
    std::wstring launcherDst = installDir + L"\\CronqLauncher.exe";
    if (_wcsicmp(launcherSrc.c_str(), launcherDst.c_str()) != 0 && FileExists(launcherSrc)) {
        if (!SafeReplaceFile(launcherSrc, launcherDst, &e))
            PostLog(L"WARN: Could not copy CronqLauncher.exe (err=" + std::to_wstring(e) + L").");
    }
    std::wstring uiSrc = FileExists(srcDir + L"\\ui\\index.html") ? (srcDir + L"\\ui") : (SelfDir() + L"\\..\\ui");
    if (DirExists(uiSrc)) CopyDirFiles(uiSrc, installDir + L"\\ui");
    PostLog(L"Replaced cronqw.exe from " + overlaySrc);

    PostProgress(58, L"[4/7] Configuring trusted Authenticode certificate...");
    if (useUiAccess) {
        RunPowerShell(
            L"$c = Get-ChildItem Cert:\\LocalMachine\\My -CodeSigningCert | Where-Object { $_.Subject -eq 'CN=Cronq Local Development' } | Select-Object -First 1; "
            L"if (-not $c) { $c = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=Cronq Local Development' -CertStoreLocation Cert:\\LocalMachine\\My }; "
            L"$tmp = Join-Path $env:TEMP 'cronq_dev.cer'; Export-Certificate -Cert $c -FilePath $tmp -Force | Out-Null; "
            L"Import-Certificate -FilePath $tmp -CertStoreLocation Cert:\\LocalMachine\\Root | Out-Null; "
            L"Import-Certificate -FilePath $tmp -CertStoreLocation Cert:\\LocalMachine\\TrustedPublisher | Out-Null; "
            L"Remove-Item $tmp -Force -ErrorAction SilentlyContinue; "
            L"Set-AuthenticodeSignature -FilePath " + PsQuote(installDir + L"\\cronqw.exe") + L" -Certificate $c | Out-Null; "
            L"Set-AuthenticodeSignature -FilePath " + PsQuote(installDir + L"\\cronqsvc.exe") + L" -Certificate $c | Out-Null; "
            L"Set-AuthenticodeSignature -FilePath " + PsQuote(installDir + L"\\cronq_dx_hook.dll") + L" -Certificate $c | Out-Null");
        PostLog(L"Certificate trusted & binaries signed.");
#ifdef NDEBUG
        const std::wstring mainBin = installDir + L"\\cronqw.exe";
        const std::wstring svcBin = installDir + L"\\cronqsvc.exe";
        const std::wstring hookBin = installDir + L"\\cronq_dx_hook.dll";
        for (const auto& checkBin : {mainBin, svcBin, hookBin}) {
            if (FileExists(checkBin) && !lg::VerifyAuthenticodeSignature(checkBin)) {
                std::wstring errMsg = L"Signature verification failed for " + checkBin;
                PostLog(L"ERROR: " + errMsg);
                SendJsonToUi("{\"type\":\"installError\",\"text\":\"" + JsonEscape(Narrow(errMsg)) + "\"}");
                SendJsonToUi("{\"type\":\"done\"}");
                g_busy.store(false);
                return;
            }
        }
        PostLog(L"Companion Authenticode signatures verified.");
#endif
    }

    PostProgress(72, L"[5/7] Applying configuration (preserving saved preferences)...");
    ApplyInstallDefaultsPreservingUser(lowEnd, installDir, autoStart);

    PostProgress(85, L"[6/7] Updating Desktop & Start Menu shortcuts...");
    if (shortcuts) {
        std::wstring iconPath = FileExists(SelfDir() + L"\\..\\..\\assets\\toolkit.ico")
                                    ? (SelfDir() + L"\\..\\..\\assets\\toolkit.ico")
                                    : FileExists(SelfDir() + L"\\..\\..\\..\\assets\\toolkit.ico")
                                          ? (SelfDir() + L"\\..\\..\\..\\assets\\toolkit.ico")
                                          : (installDir + L"\\CronqLauncher.exe");
        std::wstring shortcutTarget = FileExists(installDir + L"\\CronqLauncher.exe")
                                          ? (installDir + L"\\CronqLauncher.exe")
                                          : (installDir + L"\\cronqw.exe");
        RunPowerShell(
            L"$ws = New-Object -ComObject WScript.Shell; "
            L"$links = @(\"$env:USERPROFILE\\OneDrive\\Desktop\\SRIRAMGANDHI'S TOOLKIT.lnk\","
            L"\"$env:USERPROFILE\\Desktop\\SRIRAMGANDHI'S TOOLKIT.lnk\","
            L"\"$env:APPDATA\\Microsoft\\Windows\\Start Menu\\Programs\\Cronq.lnk\"); "
            L"foreach ($l in $links) { $d = Split-Path $l -Parent; if (Test-Path $d) { "
            L"$s = $ws.CreateShortcut($l); $s.TargetPath = " + PsQuote(shortcutTarget) + L"; "
            L"$s.WorkingDirectory = " + PsQuote(installDir) + L"; $s.IconLocation = " + PsQuote(iconPath + L",0") + L"; $s.Save(); "
            L"$b = [IO.File]::ReadAllBytes($l); $b[0x15] = $b[0x15] -bor 0x20; [IO.File]::WriteAllBytes($l, $b) } }");
        PostLog(L"Shortcuts updated -> CronqLauncher.exe (Run as Administrator).");
    }

    PostProgress(95, L"[7/7] Configuring CronqSvc watchdog...");
    std::wstring binArg = L"\"" + installDir + L"\\cronqsvc.exe\"";
    std::wstring startTypePs = autoStart ? L"Automatic" : L"Manual";
    RunPowerShell(
        L"if (Get-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue) { sc.exe delete CronqSvc | Out-Null; Start-Sleep -Milliseconds 500 }; "
        L"New-Service -Name 'CronqSvc' -BinaryPathName " + PsQuote(binArg) + L" -DisplayName 'Cronq Watchdog Service' -StartupType " + startTypePs + L" | Out-Null; "
        L"sc.exe failure CronqSvc reset= 0 actions= restart/1000/restart/1000/restart/1000 | Out-Null");
    ApplyAutoStartPolicy(autoStart);
    if (autoStart) {
        RunPowerShell(L"Start-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue");
        PostLog(L"CronqSvc installed & started (LocalSystem, Automatic).");
    } else {
        PostLog(L"CronqSvc installed as Manual (auto-start OFF). Nothing runs at boot until enabled.");
    }

    GitCommitInfo latest = downloadedRel.ok ? downloadedRel : FetchLatestGitInfo();
    if (latest.ok) {
        if (latest.isRelease && !latest.tag.empty()) WriteStoredReleaseTag(ReleaseKey(latest));
        else if (!latest.sha.empty()) WriteStoredCommitSha(latest.sha);
        SendGitCommitToUi(latest, false);
    }
    std::string activeTk = SanitizeKey(ReadIniStr(L"Hotkeys", L"toggle_key", L"c", ConfigIniPath()), "c");
    if (!activeTk.empty()) activeTk[0] = static_cast<char>(toupper(static_cast<unsigned char>(activeTk[0])));
    PostProgress(100, L"Installation complete! Press Alt+" + Widen(activeTk) + L" to toggle Cronq.");
    SendSysInfo();
    SendJsonToUi("{\"type\":\"done\"}");
    g_busy.store(false);
}

void RunGitHubUpdateWorker(std::wstring installDir) {
    PostProgress(15, L"Checking GitHub Releases (SriramGandhiS/cronqai)...");
    GitCommitInfo info = FetchLatestGitInfo();
    if (!info.ok) {
        PostLog(L"GitHub API unreachable.");
        PostProgress(100, L"Could not reach GitHub.");
        SendJsonToUi("{\"type\":\"done\"}");
        g_busy.store(false);
        return;
    }

    SendGitCommitToUi(info, IsUpdateAvailable(installDir, info));
    if (info.isRelease && !info.zipUrl.empty()) {
        PostLog(L"[UPDATE] Latest release: " + Widen(info.tag) + L" (" + Widen(info.date) + L")");
        PostProgress(35, L"Downloading & verifying SHA-256 for " + Widen(info.tag) + L"...");
        std::wstring extractedDir;
        if (!DownloadAndExtractRelease(info, &extractedDir)) {
            SendJsonToUi("{\"type\":\"installError\",\"text\":\"Failed to download/verify GitHub Release " + JsonEscape(info.tag) + ".\"}");
            PostProgress(100, L"Release download failed.");
            SendSysInfo();
            SendJsonToUi("{\"type\":\"done\"}");
            g_busy.store(false);
            return;
        }
        PostProgress(78, L"Preparing detached backup & rollback updater...");
        const bool portable = lg::IsPortableMode();
        std::wstring targetDir = portable ? SelfDir() : installDir;
        std::wstring selfExe = SelfExePath();
        std::wstring selfDir = SelfDir();
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring helperPath = std::wstring(tmp) + L"cronq_updater.ps1";
        std::wstring zipTemp = std::wstring(tmp) + L"cronqai-release.zip";
        std::wstring exTemp = std::wstring(tmp) + L"cronqai_rel";
        std::wstring logFile = LauncherLogPath();
        std::wstring lastRelFile = LastReleasePath();
        std::string newKey = ReleaseKey(info);
        std::string asCfg = ReadIniStr(L"Launcher", L"auto_start", L"false", ConfigIniPath());
        bool autoStartEnabled = (!portable && (_stricmp(asCfg.c_str(), "true") == 0 || asCfg == "1"));

        std::wstring ps;
        ps += L"$ErrorActionPreference = 'Stop'\r\n";
        ps += L"$src = " + PsQuote(extractedDir) + L"\r\n";
        ps += L"$dst = " + PsQuote(targetDir) + L"\r\n";
        ps += L"$selfExe = " + PsQuote(selfExe) + L"\r\n";
        ps += L"$selfDir = " + PsQuote(selfDir) + L"\r\n";
        ps += L"$log = " + PsQuote(logFile) + L"\r\n";
        ps += L"$lastRelFile = " + PsQuote(lastRelFile) + L"\r\n";
        ps += L"$newKey = " + PsQuote(Widen(newKey)) + L"\r\n";
        ps += L"$zipTemp = " + PsQuote(zipTemp) + L"\r\n";
        ps += L"$exTemp = " + PsQuote(exTemp) + L"\r\n";
        ps += L"$portable = " + std::wstring(portable ? L"$true" : L"$false") + L"\r\n";
        ps += L"$autoStart = " + std::wstring(autoStartEnabled ? L"$true" : L"$false") + L"\r\n";
        ps += L"$parentPid = " + std::to_wstring(GetCurrentProcessId()) + L"\r\n";
        ps += L"$bak = Join-Path $dst '.cronq_update_backup'\r\n";
        ps += L"function Log($m) { Add-Content -Path $log -Value ('[' + (Get-Date -Format 'HH:mm:ss') + '] [UPDATER] ' + $m) }\r\n";
        ps += L"Log 'Waiting for CronqLauncher to exit...'\r\n";
        ps += L"for ($i=0; $i -lt 30; $i++) { if (-not (Get-Process -Id $parentPid -ErrorAction SilentlyContinue)) { break }; Start-Sleep -Milliseconds 200 }\r\n";
        ps += L"$wasSvcRunning = $false\r\n";
        ps += L"if (-not $portable) {\r\n";
        ps += L"  $sv = Get-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue\r\n";
        ps += L"  if ($sv -and $sv.Status -eq 'Running') { $wasSvcRunning = $true }\r\n";
        ps += L"  Stop-Service -Name 'CronqSvc' -Force -ErrorAction SilentlyContinue\r\n";
        ps += L"}\r\n";
        ps += L"$cli = Join-Path $dst 'cronq.exe'; if (Test-Path $cli) { & $cli kill 2>$null | Out-Null }\r\n";
        ps += L"for ($i=0; $i -lt 15; $i++) { if (-not (Get-Process cronqw -ErrorAction SilentlyContinue) -and ($portable -or -not (Get-Process cronqsvc -ErrorAction SilentlyContinue))) { break }; Start-Sleep -Milliseconds 300 }\r\n";
        ps += L"Remove-Item $bak -Recurse -Force -ErrorAction SilentlyContinue\r\n";
        ps += L"New-Item -ItemType Directory -Path $bak -Force | Out-Null\r\n";
        ps += L"$files = @('cronqw.exe','cronqw_uia.exe','cronq.exe','cronqsvc.exe','cronq_dx_hook.dll','WebView2Loader.dll','CronqLauncher.exe')\r\n";
        ps += L"try {\r\n";
        ps += L"  foreach ($f in $files) { $p = Join-Path $dst $f; if (Test-Path $p) { Copy-Item $p (Join-Path $bak $f) -Force } }\r\n";
        ps += L"  if (Test-Path (Join-Path $dst 'ui')) { Copy-Item (Join-Path $dst 'ui') (Join-Path $bak 'ui') -Recurse -Force }\r\n";
        ps += L"  if ((Test-Path $selfExe) -and ($selfDir -ne $dst)) { Copy-Item $selfExe (Join-Path $bak 'self_launcher.exe') -Force }\r\n";
        ps += L"  $selfHtml = Join-Path $selfDir 'ui\\launcher.html'\r\n";
        ps += L"  if ((Test-Path $selfHtml) -and ($selfDir -ne $dst)) { Copy-Item $selfHtml (Join-Path $bak 'self_launcher.html') -Force }\r\n";
        ps += L"  $ovSrc = if (-not $portable -and (Test-Path (Join-Path $src 'cronqw_uia.exe'))) { Join-Path $src 'cronqw_uia.exe' } else { Join-Path $src 'cronqw.exe' }\r\n";
        ps += L"  if (Test-Path $ovSrc) { Copy-Item $ovSrc (Join-Path $dst 'cronqw.exe') -Force }\r\n";
        ps += L"  foreach ($f in @('cronq.exe','cronqsvc.exe','cronq_dx_hook.dll','WebView2Loader.dll','cronqw_uia.exe')) {\r\n";
        ps += L"    $sp = Join-Path $src $f; if (Test-Path $sp) { Copy-Item $sp (Join-Path $dst $f) -Force }\r\n";
        ps += L"  }\r\n";
        ps += L"  if (Test-Path (Join-Path $src 'ui')) { Copy-Item (Join-Path $src 'ui\\*') (Join-Path $dst 'ui\\') -Recurse -Force }\r\n";
        ps += L"  $newLauncher = Join-Path $src 'CronqLauncher.exe'\r\n";
        ps += L"  if (Test-Path $newLauncher) {\r\n";
        ps += L"    Copy-Item $newLauncher $selfExe -Force\r\n";
        ps += L"    $dstLauncher = Join-Path $dst 'CronqLauncher.exe'\r\n";
        ps += L"    if ($dstLauncher -ne $selfExe) { Copy-Item $newLauncher $dstLauncher -Force }\r\n";
        ps += L"    if (Test-Path (Join-Path $src 'ui\\launcher.html')) { $lui = Join-Path $selfDir 'ui'; if (Test-Path $lui) { Copy-Item (Join-Path $src 'ui\\launcher.html') (Join-Path $lui 'launcher.html') -Force } }\r\n";
        ps += L"  }\r\n";
        ps += L"  if (-not $portable) {\r\n";
        ps += L"    $c = Get-ChildItem Cert:\\LocalMachine\\My -CodeSigningCert | Where-Object { $_.Subject -eq 'CN=Cronq Local Development' } | Select-Object -First 1\r\n";
        ps += L"    if ($c) { foreach ($sf in @('cronqw.exe','cronqsvc.exe','cronq_dx_hook.dll')) { $sp = Join-Path $dst $sf; if (Test-Path $sp) { Set-AuthenticodeSignature -FilePath $sp -Certificate $c | Out-Null } } }\r\n";
        ps += L"    if ($wasSvcRunning -and $autoStart) { Start-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue }\r\n";
        ps += L"  }\r\n";
        ps += L"  if (-not [string]::IsNullOrWhiteSpace($newKey)) { Set-Content -Path $lastRelFile -Value $newKey -Encoding ascii }\r\n";
        ps += L"  Log 'Update applied successfully (config.ini, dx_targets.txt, license.dat preserved).'\r\n";
        ps += L"} catch {\r\n";
        ps += L"  Log ('UPDATE FAILED — rolling back: ' + $_.Exception.Message)\r\n";
        ps += L"  foreach ($f in $files) { $bp = Join-Path $bak $f; if (Test-Path $bp) { Copy-Item $bp (Join-Path $dst $f) -Force } }\r\n";
        ps += L"  if (Test-Path (Join-Path $bak 'ui')) { Copy-Item (Join-Path $bak 'ui\\*') (Join-Path $dst 'ui\\') -Recurse -Force }\r\n";
        ps += L"  $bs = Join-Path $bak 'self_launcher.exe'; if (Test-Path $bs) { Copy-Item $bs $selfExe -Force }\r\n";
        ps += L"  $bh = Join-Path $bak 'self_launcher.html'; if (Test-Path $bh) { Copy-Item $bh (Join-Path $selfDir 'ui\\launcher.html') -Force }\r\n";
        ps += L"  if ((-not $portable) -and $wasSvcRunning -and $autoStart) { Start-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue }\r\n";
        ps += L"} finally {\r\n";
        ps += L"  Remove-Item $bak -Recurse -Force -ErrorAction SilentlyContinue\r\n";
        ps += L"  Remove-Item $zipTemp -Force -ErrorAction SilentlyContinue\r\n";
        ps += L"  Remove-Item $exTemp -Recurse -Force -ErrorAction SilentlyContinue\r\n";
        ps += L"}\r\n";
        ps += L"Start-Process -FilePath $selfExe -ArgumentList '--updated' -WorkingDirectory $selfDir\r\n";
        ps += L"Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue\r\n";

        {
            std::string utf8 = Narrow(ps);
            std::ofstream hf(helperPath, std::ios::binary | std::ios::trunc);
            if (hf.is_open()) { hf.write(utf8.data(), static_cast<std::streamsize>(utf8.size())); hf.close(); }
        }
        PostProgress(100, L"Launching detached updater for " + Widen(info.tag) + L"...");
        PostLog(L"[UPDATE] Spawning detached helper: " + helperPath);
        std::wstring cmd = L"\"powershell.exe\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + helperPath + L"\"";
        STARTUPINFOW si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                           DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW,
                           nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            Sleep(300);
            PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
            g_busy.store(false);
            return;
        }
        PostLog(L"[UPDATE] ERROR: Failed spawning detached updater (err=" + std::to_wstring(GetLastError()) + L").");
        SendSysInfo();
        SendJsonToUi("{\"type\":\"done\"}");
        g_busy.store(false);
        return;
    }

    PostLog(L"No GitHub Release published yet — latest commit: " + Widen(info.date) + L" (" + Widen(info.sha) + L") — " + Widen(info.message));
    PostProgress(60, L"Syncing UI assets from main...");
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring zipPath = std::wstring(tmp) + L"cronqai-main.zip";
    if (DownloadFile(L"codeload.github.com", OBF_WSTR(L"/SriramGandhiS/cronqai/zip/refs/heads/main"), zipPath)) {
        PostProgress(88, L"Extracting UI assets...");
        DWORD psRc = RunPowerShell(
            L"$ErrorActionPreference = 'Stop'; "
            L"$ex = Join-Path $env:TEMP 'cronqai_upd'; Remove-Item $ex -Recurse -Force -ErrorAction SilentlyContinue; "
            L"Expand-Archive -Path " + PsQuote(zipPath) + L" -DestinationPath $ex -Force; "
            L"$ui = Join-Path $ex 'cronqai-main\\windows\\ui\\*'; "
            L"if (Test-Path " + PsQuote(installDir + L"\\ui") + L") { Copy-Item $ui " + PsQuote(installDir + L"\\ui\\") + L" -Recurse -Force }; "
            L"if (Test-Path " + PsQuote(SelfDir() + L"\\ui") + L") { Copy-Item (Join-Path $ex 'cronqai-main\\windows\\ui\\launcher.html') " + PsQuote(SelfDir() + L"\\ui\\launcher.html") + L" -Force }; "
            L"Remove-Item $ex -Recurse -Force -ErrorAction SilentlyContinue");
        DeleteFileW(zipPath.c_str());
        if (psRc == 0) {
            if (!info.sha.empty()) WriteStoredCommitSha(info.sha);
            SendGitCommitToUi(info, false);
            PostLog(L"Synced latest GitHub UI into " + installDir + L"\\ui.");
            PostProgress(100, L"Updated UI from GitHub!");
        } else {
            PostLog(L"ERROR: Failed extracting GitHub archive (code " + std::to_wstring(psRc) + L").");
            PostProgress(100, L"Update extraction failed.");
        }
    } else {
        PostLog(L"ERROR: Failed downloading GitHub archive.");
        PostProgress(100, L"GitHub download failed.");
    }
    SendSysInfo();
    SendJsonToUi("{\"type\":\"done\"}");
    g_busy.store(false);
}

void SendCrashReport() {
    std::wstring logDir = LauncherDataDir();
    std::string tail;
    auto readTail = [&](const std::wstring& path, size_t maxBytes) {
        std::ifstream f(path);
        if (!f.is_open()) return std::string();
        std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (all.size() > maxBytes) all = all.substr(all.size() - maxBytes);
        return all;
    };
    std::string launchTxt = readTail(logDir + L"\\launcher.log", 4096);
    std::string crashTxt = readTail(logDir + L"\\crash.log", 2048);
    std::string cronqTxt = readTail(logDir + L"\\cronq.log", 4096);
    std::string summary = "✓ No active crashes detected — all systems healthy.";
    bool hasError = false;
    if (cronqTxt.find("0x80070057") != std::string::npos) {
        summary = "⚠ Detected WebView2 0x80070057 (windowed UIAccess conflict) -> Click REPAIR / REINSTALL.";
        hasError = true;
    } else if (cronqTxt.find("WebView2 unavailable") != std::string::npos) {
        summary = "⚠ WebView2 Runtime missing or unavailable -> Click AUTO-FIX ALL ISSUES.";
        hasError = true;
    } else if (crashTxt.find("code 740") != std::string::npos && cronqTxt.find("Controller created") == std::string::npos) {
        summary = "⚠ Detected code 740 elevation block -> Click REPAIR / REINSTALL to switch to CronqSvc.";
        hasError = true;
    }
    if (!launchTxt.empty()) tail += "=== launcher.log ===\n" + launchTxt + "\n";
    if (!crashTxt.empty()) tail += "=== crash.log ===\n" + crashTxt + "\n";
    if (!cronqTxt.empty()) tail += "=== cronq.log ===\n" + cronqTxt + "\n";
    SendJsonToUi("{\"type\":\"crashReport\",\"hasError\":" + std::string(hasError ? "true" : "false") +
                 ",\"summary\":\"" + JsonEscape(summary) + "\",\"tail\":\"" + JsonEscape(tail) + "\"}");
}

void BackupConfigDialog(const std::wstring& installDir) {
    wchar_t fileBuf[MAX_PATH] = L"cronq-config-backup.cronqbak";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"Cronq Backup (*.cronqbak)\0*.cronqbak\0INI Files (*.ini)\0*.ini\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"cronqbak";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    ofn.lpstrTitle = L"Backup Cronq Configuration";
    if (!GetSaveFileNameW(&ofn)) return;

    auto readAll = [](const std::wstring& p) {
        std::ifstream f(p, std::ios::binary);
        if (!f.is_open()) return std::string();
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    std::string cfgData = readAll(ConfigIniPath());
    std::string dxData = readAll(DxTargetsPath(installDir));
    std::string bundle = "###CRONQ_CONFIG_INI###\n" + cfgData;
    if (!bundle.empty() && bundle.back() != '\n') bundle.push_back('\n');
    bundle += "###CRONQ_DX_TARGETS###\n" + dxData;

    std::ofstream out(fileBuf, std::ios::binary | std::ios::trunc);
    bool ok = false;
    if (out.is_open()) {
        out.write(bundle.data(), static_cast<std::streamsize>(bundle.size()));
        ok = out.good();
        out.close();
    }
    PostLog(ok ? (L"[BACKUP] Saved config backup to " + std::wstring(fileBuf))
               : (L"[BACKUP] ERROR: Could not write backup to " + std::wstring(fileBuf)));
    SendJsonToUi(std::string("{\"type\":\"backupResult\",\"ok\":") + (ok ? "true" : "false") +
                 ",\"path\":\"" + JsonEscape(Narrow(fileBuf)) + "\"}");
}

void RestoreConfigDialog(const std::wstring& installDir) {
    wchar_t fileBuf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"Cronq Backup (*.cronqbak;*.ini)\0*.cronqbak;*.ini\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    ofn.lpstrTitle = L"Restore Cronq Configuration";
    if (!GetOpenFileNameW(&ofn)) return;

    std::ifstream in(fileBuf, std::ios::binary);
    if (!in.is_open()) {
        PostLog(L"[RESTORE] ERROR: Could not read " + std::wstring(fileBuf));
        SendJsonToUi("{\"type\":\"restoreResult\",\"ok\":false}");
        return;
    }
    std::string rawContent((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::string content;
    content.reserve(rawContent.size());
    for (size_t i = 0; i < rawContent.size(); ++i) {
        if (rawContent[i] == '\r') {
            content.push_back('\n');
            if (i + 1 < rawContent.size() && rawContent[i + 1] == '\n') ++i;
        } else {
            content.push_back(rawContent[i]);
        }
    }

    const std::string hdrCfg = "###CRONQ_CONFIG_INI###\n";
    const std::string hdrDx = "###CRONQ_DX_TARGETS###\n";
    std::string cfgData, dxData;
    bool hasDx = false;
    size_t pCfg = content.find(hdrCfg);
    size_t pDx = content.find(hdrDx);
    if (pCfg != std::string::npos || pDx != std::string::npos) {
        if (pCfg == std::string::npos || pDx == std::string::npos || pDx <= pCfg) {
            PostLog(L"[RESTORE] ERROR: Backup file markers are malformed.");
            SendJsonToUi("{\"type\":\"restoreResult\",\"ok\":false}");
            return;
        }
        size_t s = pCfg + hdrCfg.size();
        cfgData = content.substr(s, pDx - s);
        dxData = content.substr(pDx + hdrDx.size());
        hasDx = true;
    } else {
        cfgData = content;
    }
    auto isValidIni = [](const std::string& text) {
        if (text.find("###CRONQ_") != std::string::npos) return false;
        bool hasSection = false, hasKv = false;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t nl = text.find('\n', pos);
            std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
            pos = (nl == std::string::npos) ? text.size() : (nl + 1);
            size_t b = 0; while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
            size_t e = line.size(); while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t')) --e;
            if (b == e || line[b] == ';' || line[b] == '#') continue;
            if (line[b] == '[' && line[e - 1] == ']' && e - b > 2) hasSection = true;
            else if (line.find('=', b) != std::string::npos && line.find('=', b) > b && line.find('=', b) < e) hasKv = true;
        }
        return hasSection && hasKv;
    };
    if (!isValidIni(cfgData)) {
        PostLog(L"[RESTORE] ERROR: Invalid backup/INI content — missing [Section] or key=value entries.");
        SendJsonToUi("{\"type\":\"restoreResult\",\"ok\":false}");
        return;
    }
    bool ok = false;
    std::ofstream cOut(ConfigIniPath(), std::ios::binary | std::ios::trunc);
    if (cOut.is_open()) {
        cOut.write(cfgData.data(), static_cast<std::streamsize>(cfgData.size()));
        ok = cOut.good();
        cOut.close();
    }
    if (ok && hasDx) {
        std::wstring dxPath = DxTargetsPath(installDir);
        if (lg::IsPortableMode() || (!installDir.empty() && DirExists(installDir))) {
            std::ofstream tOut(dxPath, std::ios::binary | std::ios::trunc);
            if (tOut.is_open()) {
                tOut.write(dxData.data(), static_cast<std::streamsize>(dxData.size()));
                tOut.close();
            }
        }
    }
    if (ok) {
        const bool portable = lg::IsPortableMode();
        std::string hook = ReadIniStr(L"Launcher", L"dx_hook_mode", portable ? L"off" : L"auto", ConfigIniPath());
        ApplyDxHookFlag(installDir, (_stricmp(hook.c_str(), "off") == 0) ? "off" : "auto");
        std::string as = ReadIniStr(L"Launcher", L"auto_start", L"false", ConfigIniPath());
        if (!portable) ApplyAutoStartPolicy(_stricmp(as.c_str(), "true") == 0 || as == "1");
        if (FileExists(installDir + L"\\cronq.exe")) RunProcessWait(installDir + L"\\cronq.exe", L"--reload-config");
        SendCurrentConfig(installDir);
        SendSysInfo();
    }
    PostLog(ok ? (L"[RESTORE] Restored configuration from " + std::wstring(fileBuf))
               : (L"[RESTORE] ERROR: Failed writing restored config."));
    SendJsonToUi(std::string("{\"type\":\"restoreResult\",\"ok\":") + (ok ? "true" : "false") +
                 ",\"path\":\"" + JsonEscape(Narrow(fileBuf)) + "\"}");
}

void CleanCacheAndLogs() {
    size_t filesRemoved = 0;
    uint64_t bytesFreed = 0;
    auto deleteFileCounted = [&](const std::wstring& path) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) && !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            if (DeleteFileW(path.c_str())) {
                ++filesRemoved;
                bytesFreed += sz;
            }
        }
    };
    auto cleanDirRecursive = [&](auto&& self, const std::wstring& dir) -> void {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring p = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                self(self, p);
                RemoveDirectoryW(p.c_str());
            } else {
                deleteFileCounted(p);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };

    auto cleanLogsIn = [&](const std::wstring& dir) {
        if (!DirExists(dir)) return;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring name = fd.cFileName;
            std::wstring low = name;
            std::transform(low.begin(), low.end(), low.begin(), ::towlower);
            // Strictly preserve config.ini, dx_targets.txt, license.dat, session.key, .active_session, used_nonces.txt.
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (low == L"snaps" || low == L"screenshots" || low == L"cache") cleanDirRecursive(cleanDirRecursive, dir + L"\\" + name);
            } else {
                if (low == L"launcher.log" || low == L"cronq.log" || low == L"crash.log" ||
                    low.find(L"cronq.log.") == 0 || low.find(L"snap_") == 0 ||
                    (low.size() > 4 && low.substr(low.size() - 4) == L".dmp") ||
                    (low.size() > 4 && low.substr(low.size() - 4) == L".old")) {
                    deleteFileCounted(dir + L"\\" + name);
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };

    cleanLogsIn(LauncherDataDir());
    if (!lg::IsPortableMode()) {
        wchar_t appData[MAX_PATH]{};
        GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
        if (appData[0]) cleanLogsIn(std::wstring(appData) + L"\\cronq");
    }

    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring tmpDir(tmp);
    WIN32_FIND_DATAW tfd{};
    HANDLE th = FindFirstFileW((tmpDir + L"cronq*").c_str(), &tfd);
    if (th != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = tfd.cFileName;
            std::wstring low = name;
            std::transform(low.begin(), low.end(), low.begin(), ::towlower);
            if (low == L"cronq_updater.ps1" || low.find(L"cronqai") == 0) {
                std::wstring full = tmpDir + name;
                if (tfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    cleanDirRecursive(cleanDirRecursive, full);
                    RemoveDirectoryW(full.c_str());
                } else {
                    deleteFileCounted(full);
                }
            }
        } while (FindNextFileW(th, &tfd));
        FindClose(th);
    }

    double kb = static_cast<double>(bytesFreed) / 1024.0;
    char msg[160];
    snprintf(msg, sizeof(msg), "Cleaned %zu file(s) (%.1f KB freed). config.ini & license.dat preserved.", filesRemoved, kb);
    PostLog(L"[CLEAN] " + Widen(msg));
    SendCrashReport();
    SendJsonToUi("{\"type\":\"cacheCleaned\",\"files\":" + std::to_string(filesRemoved) +
                 ",\"message\":\"" + JsonEscape(msg) + "\"}");
}

void SafeExitStopService(const std::wstring& installDir) {
    lg::ClearActiveSession();
    PostLog(L"[SAFE EXIT] Active session cleared.");
    if (FileExists(installDir + L"\\cronq.exe")) {
        RunProcessWait(installDir + L"\\cronq.exe", L"kill");
    }
    for (int i = 0; i < 10 && IsProcessRunningByName(L"cronqw.exe"); ++i) Sleep(250);
    if (IsProcessRunningByName(L"cronqw.exe")) {
        RunPowerShell(L"taskkill /F /IM cronqw.exe 2>$null");
    }
    if (!lg::IsPortableMode()) {
        SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        bool stoppedViaScm = false;
        if (scm) {
            SC_HANDLE svc = OpenServiceW(scm, L"CronqSvc", SERVICE_STOP | SERVICE_QUERY_STATUS);
            if (svc) {
                SERVICE_STATUS ss{};
                if (ControlService(svc, SERVICE_CONTROL_STOP, &ss)) stoppedViaScm = true;
                CloseServiceHandle(svc);
            }
            CloseServiceHandle(scm);
        }
        if (!stoppedViaScm) {
            RunPowerShell(L"Stop-Service -Name 'CronqSvc' -Force -ErrorAction SilentlyContinue");
        }
        for (int i = 0; i < 12 && CheckCronqSvcRunning(); ++i) Sleep(250);
    }
    SendSysInfo();
    std::string summary = lg::IsPortableMode()
                              ? "Safe Exit complete — session cleared and Cronq stopped."
                              : "Safe Exit complete — session cleared, Cronq & CronqSvc stopped.";
    PostLog(L"[SAFE EXIT] " + Widen(summary));
    SendJsonToUi("{\"type\":\"safeExitDone\",\"ok\":true,\"message\":\"" + JsonEscape(summary) + "\"}");
}

void HandleWebMessage(const std::string& json) {
    std::map<std::string, std::string> fields;
    if (!cronq::json::ParseFlat(json, &fields)) return;
    std::string type = fields["type"];
    if (type == "init") {
        SendSysInfo();
        SendCurrentConfig(g_sys.existingDir.empty() ? (lg::IsPortableMode() ? SelfDir() : L"C:\\Program Files\\Cronq") : g_sys.existingDir);
        SendCrashReport();
        RunLicenseEvaluation("");
        std::wstring existingDir = g_sys.existingDir;
        SpawnWorker([existingDir]() {
            GitCommitInfo info = FetchLatestGitInfo();
            if (g_shuttingDown.load()) return;
            if (info.ok) {
                bool upd = !g_justUpdated && IsUpdateAvailable(existingDir, info);
                SendGitCommitToUi(info, upd);
            } else {
                SendJsonToUi("{\"type\":\"gitInfo\",\"text\":\"Offline / unreachable\",\"sha\":\"\",\"message\":\"Could not reach GitHub\",\"updateAvailable\":false,\"checked\":true}");
            }
            RunLicenseEvaluation("");
        });
    } else if (type == "copyHwid") {
        if (g_hwid.empty()) g_hwid = lg::ComputeHwidHash();
        bool ok = CopyTextToClipboard(Widen(g_hwid));
        PostLog(ok ? (L"[HWID] Copied HWID to clipboard: " + Widen(g_hwid)) : L"[HWID] ERROR: Clipboard busy.");
        SendJsonToUi(ok ? "{\"type\":\"hwidCopied\",\"ok\":true}" : "{\"type\":\"hwidCopied\",\"ok\":false}");
    } else if (type == "activateKey") {
        RunLicenseEvaluation(fields["key"]);
    } else if (type == "retryManifest") {
        std::wstring existingDir = g_sys.existingDir;
        SpawnWorker([existingDir]() {
            GitCommitInfo info = FetchLatestGitInfo();
            if (g_shuttingDown.load()) return;
            if (info.ok) SendGitCommitToUi(info, IsUpdateAvailable(existingDir, info));
            RunLicenseEvaluation("");
        });
    } else if (type == "saveSettings") {
        std::wstring dir = lg::IsPortableMode() ? SelfDir() : Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        bool ok = ApplyLauncherConfig(fields["lowEnd"] == "true", fields["opacity"], fields["corner"], fields["mode"],
                                      fields["keyMode"], fields["speed"], dir, fields["dxTargets"],
                                      fields["hkToggle"], fields["hkMode"], fields["hkGhost"],
                                      fields["hkSnap"], fields["hkWriter"], fields["hkShield"] != "false",
                                      fields["autoStart"] == "true", fields["autoLaunch"] == "true",
                                      fields["updateChannel"], fields["dxHookMode"]);
        if (ok) PostLog(L"Saved & hot-reloaded config.ini.");
        SendSysInfo();
        SendJsonToUi(ok ? "{\"type\":\"saved\"}" : "{\"type\":\"saveError\"}");
    } else if (type == "setAutoStart") {
        if (lg::IsPortableMode()) {
            SendJsonToUi("{\"type\":\"autoStartError\",\"enabled\":false,\"message\":\"Auto-start is disabled in Portable Mode.\"}");
            return;
        }
        std::string prevStr = ReadIniStr(L"Launcher", L"auto_start", L"false", ConfigIniPath());
        bool prevOn = (_stricmp(prevStr.c_str(), "true") == 0 || prevStr == "1");
        bool on = (fields["enabled"] == "true");
        if (!ApplyAutoStartPolicy(on)) {
            SendSysInfo();
            SendJsonToUi(std::string("{\"type\":\"autoStartError\",\"enabled\":") + (prevOn ? "true" : "false") +
                         ",\"message\":\"Failed updating CronqSvc startup type (requires Administrator).\"}");
            return;
        }
        WritePrivateProfileStringW(L"Launcher", L"auto_start", on ? L"true" : L"false", ConfigIniPath().c_str());
        SendSysInfo();
        SendJsonToUi("{\"type\":\"saved\"}");
    } else if (type == "setChannel") {
        std::string ch = (_stricmp(fields["channel"].c_str(), "beta") == 0) ? "beta" : "stable";
        WritePrivateProfileStringW(L"Launcher", L"update_channel", Widen(ch).c_str(), ConfigIniPath().c_str());
        PostLog(L"[UPDATE] Update channel switched to: " + Widen(ch));
        std::wstring existingDir = g_sys.existingDir;
        SpawnWorker([existingDir]() {
            GitCommitInfo info = FetchLatestGitInfo();
            if (!g_shuttingDown.load() && info.ok) SendGitCommitToUi(info, IsUpdateAvailable(existingDir, info));
        });
    } else if (type == "backupConfig") {
        std::wstring dir = lg::IsPortableMode() ? SelfDir() : Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        BackupConfigDialog(dir);
    } else if (type == "restoreConfig") {
        std::wstring dir = lg::IsPortableMode() ? SelfDir() : Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        RestoreConfigDialog(dir);
    } else if (type == "cleanCache") {
        CleanCacheAndLogs();
    } else if (type == "safeExit") {
        std::wstring dir = lg::IsPortableMode() ? SelfDir() : Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        SpawnWorker([dir]() { SafeExitStopService(dir); });
    } else if (type == "browse") {
        BROWSEINFOW bi{};
        bi.hwndOwner = g_hwnd;
        bi.lpszTitle = L"Select Cronq Install Directory";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            wchar_t path[MAX_PATH]{};
            if (SHGetPathFromIDListW(pidl, path)) {
                SendJsonToUi("{\"type\":\"dir\",\"path\":\"" + JsonEscape(Narrow(path)) + "\"}");
            }
            CoTaskMemFree(pidl);
        }
    } else if (type == "detectOld") {
        SendSysInfo();
        if (!g_sys.existingDir.empty()) PostLog(L"Found existing install: " + g_sys.existingDir);
        else PostLog(L"No previous installation found.");
    } else if (type == "install" && !g_busy.load()) {
        if (lg::IsPortableMode()) {
            PostLog(L"[INSTALL] Skipped — Portable Mode runs directly from its folder without installation.");
            SendJsonToUi("{\"type\":\"done\"}");
            return;
        }
        std::wstring dir = Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        bool a = (fields["autoStart"] == "true");
        bool u = fields["uiAccess"] != "false";
        bool l = fields["lowEnd"] == "true";
        bool s = fields["shortcuts"] != "false";
        g_busy.store(true);
        g_startTick = GetTickCount64();
        SpawnWorker([dir, a, u, l, s]() { RunInstallWorker(dir, a, u, l, s); });
    } else if (type == "updateGit" && !g_busy.load()) {
        std::wstring dir = lg::IsPortableMode() ? SelfDir() : Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        g_busy.store(true);
        g_startTick = GetTickCount64();
        SpawnWorker([dir]() { RunGitHubUpdateWorker(dir); });
    } else if (type == "checkUpdate") {
        std::wstring existingDir = g_sys.existingDir;
        SpawnWorker([existingDir]() {
            GitCommitInfo info = FetchLatestGitInfo();
            if (!g_shuttingDown.load() && info.ok) SendGitCommitToUi(info, IsUpdateAvailable(existingDir, info));
        });
    } else if (type == "openUrl") {
        std::wstring url = Widen(fields["url"]);
        OpenExternalUrl(url);
    } else if (type == "getLogs") {
        SendCrashReport();
        PostLog(L"Logs refreshed.");
    } else if (type == "launch") {
        lg::GateResult gate = RunLicenseEvaluation("");
        if (!gate.allowed) {
            PostLog(L"[LAUNCH] Blocked: " + Widen(gate.message));
            return;
        }
        std::wstring dir = lg::IsPortableMode() ? SelfDir() : Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        std::wstring exe = dir + L"\\cronqw.exe";
        if (!FileExists(exe)) {
            PostLog(L"Not installed yet — click Install / Repair first.");
            return;
        }
#ifdef NDEBUG
        if (lg::IsDebuggerAttached()) {
            PostLog(L"[LAUNCH] ERROR: Debugger detected during launch.");
            return;
        }
        if (!lg::IsPortableMode()) {
            const std::wstring hookDll = dir + L"\\cronq_dx_hook.dll";
            const std::wstring svcExe = dir + L"\\cronqsvc.exe";
            if (FileExists(hookDll) && !lg::VerifyAuthenticodeSignature(hookDll)) {
                PostLog(L"[LAUNCH] ERROR: Authenticode integrity check failed for cronq_dx_hook.dll.");
                return;
            }
            if (FileExists(svcExe) && !lg::VerifyAuthenticodeSignature(svcExe)) {
                PostLog(L"[LAUNCH] ERROR: Authenticode integrity check failed for cronqsvc.exe.");
                return;
            }
        }
#endif
        int64_t nowUtc = lg::UnixNowUtc();
        std::string token;
        if (!lg::MintLaunchToken(g_hwid, nowUtc, &token)) {
            PostLog(L"[LAUNCH] ERROR: Could not mint launch token.");
            return;
        }
        lg::Manifest mf;
        {
            std::lock_guard<std::mutex> lk(g_stateMu);
            mf = g_manifest;
        }
        lg::WriteActiveSession(g_hwid, nowUtc, lg::kActiveSessionTtlSeconds, gate.usedOverride, mf.minVersion);
        std::wstring args = OBF_WSTR(L"--launch-token=") + Widen(token) + L" --show";
        std::wstring cmdLine = L"\"" + exe + L"\" " + args;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        BOOL spawned = CreateProcessW(exe.c_str(), &cmdLine[0], nullptr, nullptr, FALSE,
                                      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                                      nullptr, dir.c_str(), &si, &pi);
        if (spawned) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            INT_PTR rc = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), dir.c_str(), SW_HIDE));
            if (rc <= 32) {
                PostLog(L"[LAUNCH] ERROR: Failed to launch " + exe + L" (code " + std::to_wstring(rc) + L").");
                return;
            }
        }
        AppendLauncherLog(L"[LAUNCH] Spawned detached " + exe + L" — exiting launcher immediately.");
        if (g_controller) { g_controller->Close(); g_controller.Reset(); }
        g_webview.Reset();
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    }
}

void InitWebView(HWND hwnd) {
    if (!CheckWebView2()) {
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring wv = std::wstring(tmp) + L"MicrosoftEdgeWebview2Setup.exe";
        if (DownloadFile(L"go.microsoft.com", L"/fwlink/p/?LinkId=2124703", wv)) {
            RunProcessWait(wv, L"/silent /install");
        }
    }
    std::wstring dll = SelfDir() + L"\\WebView2Loader.dll";
    g_loader = LoadLibraryW(dll.c_str());
    if (!g_loader) {
        MessageBoxW(hwnd, (L"Missing WebView2Loader.dll at:\n" + dll).c_str(), L"Cronq Launcher Error", MB_ICONERROR);
        return;
    }
    using CreateEnvFn = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                                 ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    auto create = reinterpret_cast<CreateEnvFn>(GetProcAddress(g_loader, "CreateCoreWebView2EnvironmentWithOptions"));
    if (!create) return;

    std::wstring udf = LauncherDataDir() + L"\\launcher-wv";
    CreateDirectoryW(udf.c_str(), nullptr);

    auto envCb = new Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>(
        [hwnd](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(hr) || !env) return S_OK;
            auto ctrlCb = new Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>(
                [hwnd](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT {
                    if (FAILED(hr2) || !ctrl) return S_OK;
                    g_controller = ctrl;
                    ctrl->get_CoreWebView2(g_webview.ReleaseAndGetAddressOf());
                    ComPtr<ICoreWebView2Controller2> ctrl2;
                    if (SUCCEEDED(g_controller.As(&ctrl2))) {
                        ctrl2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, 17, 17, 20});
                    }
                    RECT rc{};
                    GetClientRect(hwnd, &rc);
                    g_controller->put_Bounds(rc);
                    g_controller->put_IsVisible(TRUE);

                    ComPtr<ICoreWebView2_3> wv3;
                    if (SUCCEEDED(g_webview.As(&wv3))) {
                        std::wstring uiDir = SelfDir() + L"\\ui";
                        if (!FileExists(uiDir + L"\\launcher.html")) uiDir = SelfDir() + L"\\..\\..\\ui";
                        wv3->SetVirtualHostNameToFolderMapping(L"cronq.launcher", uiDir.c_str(),
                                                               COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                    }
                    EventRegistrationToken tok{};
                    auto msgCb = new Handler<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*>(
                        [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                            LPWSTR raw = nullptr;
                            if (SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw) {
                                HandleWebMessage(Narrow(raw));
                                CoTaskMemFree(raw);
                            }
                            return S_OK;
                        });
                    g_webview->add_WebMessageReceived(msgCb, &tok);
                    g_webview->Navigate(L"https://cronq.launcher/launcher.html");
                    return S_OK;
                });
            env->CreateCoreWebView2Controller(hwnd, ctrlCb);
            return S_OK;
        });
    create(nullptr, udf.c_str(), nullptr, envCb);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE:
            if (g_controller) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                g_controller->put_Bounds(rc);
            }
            return 0;
        case WM_LAUNCHER_JSON: {
            auto* p = reinterpret_cast<std::wstring*>(lp);
            if (p) {
                if (g_webview) g_webview->PostWebMessageAsJson(p->c_str());
                delete p;
            }
            return 0;
        }
        case WM_DESTROY: {
            g_shuttingDown.store(true);
            MSG qm{};
            while (PeekMessageW(&qm, hwnd, WM_LAUNCHER_JSON, WM_LAUNCHER_JSON, PM_REMOVE)) {
                delete reinterpret_cast<std::wstring*>(qm.lParam);
            }
            if (g_controller) g_controller->Close();
            g_webview.Reset();
            g_controller.Reset();
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    HANDLE singleMutex = CreateMutexW(nullptr, TRUE, L"Local\\CronqLauncherSingle");
    if (singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(kClassName, nullptr)) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        CloseHandle(singleMutex);
        return 0;
    }
    if (cmdLine && wcsstr(cmdLine, L"--updated")) g_justUpdated = true;
    std::wstring oldSelf = SelfExePath() + L".old";
    if (!oldSelf.empty()) DeleteFileW(oldSelf.c_str());
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using SetDpiFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        if (auto fn = reinterpret_cast<SetDpiFn>(GetProcAddress(u32, "SetProcessDpiAwarenessContext"))) {
            fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ProbeSystem();

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = CreateSolidBrush(RGB(17, 17, 20));
    RegisterClassW(&wc);

    RECT r{0, 0, 960, 620};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int w = r.right - r.left, h = r.bottom - r.top;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    g_hwnd = CreateWindowExW(0, kClassName, L"Cronq Launcher", WS_OVERLAPPEDWINDOW,
                             x, y, w, h, nullptr, nullptr, inst, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof(dark));
    ShowWindow(g_hwnd, SW_SHOWMAXIMIZED);
    UpdateWindow(g_hwnd);
    InitWebView(g_hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_shuttingDown.store(true);
    for (int i = 0; i < 48 && g_activeWorkers.load() > 0; ++i) Sleep(25);
    if (singleMutex) CloseHandle(singleMutex);
    CoUninitialize();
    if (g_activeWorkers.load() > 0) ExitProcess(0);
    return 0;
}
