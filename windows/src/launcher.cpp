#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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
#include <string>
#include <thread>
#include <vector>

#include "jsonlite.h"
#include "webview2_include.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")

using Microsoft::WRL::ComPtr;

namespace {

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
    std::wstring existingDir;
    std::wstring lastInstalledTime;
};

HWND g_hwnd = nullptr;
HMODULE g_loader = nullptr;
ComPtr<ICoreWebView2Controller> g_controller;
ComPtr<ICoreWebView2> g_webview;
SystemInfo g_sys{};
std::atomic<bool> g_busy{false};
ULONGLONG g_startTick = 0;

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
    if (!g_hwnd) return;
    auto* p = new std::wstring(Widen(json));
    PostMessageW(g_hwnd, WM_LAUNCHER_JSON, 0, reinterpret_cast<LPARAM>(p));
}

void PostLog(const std::wstring& msg) {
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

std::wstring SelfDir() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (!n || n >= 32768) return L"";
    std::wstring s(buf, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : s.substr(0, slash);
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

    if (FileExists(L"C:\\Program Files\\Cronq\\cronqw.exe")) {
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
    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"type\":\"sys\",\"totalRamGb\":%.1f,\"freeRamGb\":%.1f,\"cpuCores\":%lu,"
             "\"lowEnd\":%s,\"webView2\":%s,\"isAdmin\":%s,\"svcRunning\":%s,"
             "\"existingDir\":\"%s\",\"lastInstalled\":\"%s\"}",
             g_sys.totalRamGb, g_sys.freeRamGb, static_cast<unsigned long>(g_sys.cpuCores),
             g_sys.lowEndRecommended ? "true" : "false",
             g_sys.webView2Installed ? "true" : "false",
             g_sys.isAdmin ? "true" : "false",
             g_sys.svcRunning ? "true" : "false",
             JsonEscape(Narrow(g_sys.existingDir)).c_str(),
             JsonEscape(Narrow(g_sys.lastInstalledTime)).c_str());
    SendJsonToUi(buf);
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
    std::string tag;
    std::string sha;
    std::string date;
    std::string message;
    std::string zipUrl;
};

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

GitCommitInfo ParseGitHubReleaseJson(const std::string& body) {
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
                if (check.size() >= 4 && _stricmp(check.c_str() + check.size() - 4, ".zip") == 0) {
                    info.zipUrl = url;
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

bool HttpGetToBuffer(const std::wstring& fullUrl, std::string* outBody, DWORD* outStatus) {
    if (outBody) outBody->clear();
    if (outStatus) *outStatus = 0;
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
            WinHttpAddRequestHeaders(req, L"User-Agent: CronqLauncher/1.0.0\r\nAccept: application/vnd.github+json\r\n", -1L, WINHTTP_ADDREQ_FLAG_ADD);
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, sz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                if (outStatus) *outStatus = status;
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

bool DownloadHttpsUrl(const std::wstring& fullUrl, const std::wstring& outFile) {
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
    std::string body;
    DWORD status = 0;
    if (HttpGetToBuffer(L"https://api.github.com/repos/SriramGandhiS/cronqai/commits/main", &body, &status) && status == 200) {
        return ParseGitHubCommitJson(body);
    }
    return {};
}

GitCommitInfo FetchLatestGitInfo() {
    std::string body;
    DWORD status = 0;
    if (HttpGetToBuffer(L"https://api.github.com/repos/SriramGandhiS/cronqai/releases/latest", &body, &status) && status == 200) {
        GitCommitInfo rel = ParseGitHubReleaseJson(body);
        if (rel.ok) return rel;
    }
    return FetchLatestGitHubCommit();
}

std::wstring LastCommitPath() {
    wchar_t localApp[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    std::wstring dir = std::wstring(localApp) + L"\\Cronq";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\last_commit.txt";
}

std::wstring LastReleasePath() {
    wchar_t localApp[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    std::wstring dir = std::wstring(localApp) + L"\\Cronq";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\last_release.txt";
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
        std::string storedTag = ReadStoredReleaseTag();
        if (!storedTag.empty()) return storedTag != latest.tag;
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
    PostLog(L"Downloading release " + Widen(rel.tag) + L" from GitHub Releases...");
    if (!DownloadHttpsUrl(Widen(rel.zipUrl), zipPath)) {
        PostLog(L"ERROR: Failed downloading release archive: " + Widen(rel.zipUrl));
        return false;
    }
    DWORD psRc = RunPowerShell(
        L"$ErrorActionPreference = 'Stop'; "
        L"Remove-Item " + PsQuote(exDir) + L" -Recurse -Force -ErrorAction SilentlyContinue; "
        L"Expand-Archive -Path " + PsQuote(zipPath) + L" -DestinationPath " + PsQuote(exDir) + L" -Force");
    if (psRc != 0) {
        PostLog(L"ERROR: Failed extracting release archive (code " + std::to_wstring(psRc) + L").");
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
    wchar_t appData[MAX_PATH]{};
    GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    std::wstring cfgDir = std::wstring(appData) + L"\\cronq";
    CreateDirectoryW(cfgDir.c_str(), nullptr);
    return cfgDir + L"\\config.ini";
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

    std::string dxTargets;
    std::ifstream tf(installDir + L"\\dx_targets.txt");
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
                      "\",\"hkShield\":" + ((hkS == "false" || hkS == "0") ? "false" : "true") + "}";
    SendJsonToUi(out);
}

bool ApplyLauncherConfig(bool lowEnd, const std::string& opacity, const std::string& corner, const std::string& mode,
                         const std::string& keyMode, const std::string& speed, const std::wstring& installDir,
                         const std::string& dxTargets, const std::string& hkT, const std::string& hkM,
                         const std::string& hkG, const std::string& hkP, const std::string& hkW, bool hkShield) {
    std::wstring cfg = ConfigIniPath();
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

    std::ofstream t(installDir + L"\\dx_targets.txt", std::ios::trunc);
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
    if (!ok) PostLog(L"ERROR: Failed writing one or more fields to " + cfg);
    if (FileExists(installDir + L"\\cronq.exe")) {
        DWORD rc = RunProcessWait(installDir + L"\\cronq.exe", L"--reload-config");
        if (rc != 0) PostLog(L"Note: cronq.exe --reload-config returned code " + std::to_wstring(rc) + L" (overlay may not be running yet).");
    }
    return ok;
}

void ApplyInstallDefaultsPreservingUser(bool lowEnd, const std::wstring& installDir) {
    std::wstring cfg = ConfigIniPath();
    std::string dxTargets;
    std::ifstream tf(installDir + L"\\dx_targets.txt");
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
        !(hkS == "false" || hkS == "0"));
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
    std::wstring uiSrc = FileExists(srcDir + L"\\ui\\index.html") ? (srcDir + L"\\ui") : (SelfDir() + L"\\..\\ui");
    if (DirExists(uiSrc)) CopyDirFiles(uiSrc, installDir + L"\\ui");

    std::wstring overlaySrc = (useUiAccess && FileExists(srcDir + L"\\cronqw_uia.exe"))
                                  ? (srcDir + L"\\cronqw_uia.exe")
                                  : (srcDir + L"\\cronqw.exe");
    DWORD copyErr = 0;
    bool okMain = SafeReplaceFile(overlaySrc, installDir + L"\\cronqw.exe", &copyErr);
    DWORD e = 0;
    if (!SafeReplaceFile(srcDir + L"\\cronq.exe", installDir + L"\\cronq.exe", &e))
        PostLog(L"WARN: Could not replace cronq.exe (err=" + std::to_wstring(e) + L").");
    if (!SafeReplaceFile(srcDir + L"\\cronqsvc.exe", installDir + L"\\cronqsvc.exe", &e))
        PostLog(L"WARN: Could not replace cronqsvc.exe (err=" + std::to_wstring(e) + L").");
    if (!SafeReplaceFile(srcDir + L"\\cronq_dx_hook.dll", installDir + L"\\cronq_dx_hook.dll", &e))
        PostLog(L"WARN: Could not replace cronq_dx_hook.dll (err=" + std::to_wstring(e) + L").");
    if (!SafeReplaceFile(srcDir + L"\\WebView2Loader.dll", installDir + L"\\WebView2Loader.dll", &e))
        PostLog(L"WARN: Could not replace WebView2Loader.dll (err=" + std::to_wstring(e) + L").");
    if (!okMain) {
        std::wstring errMsg = L"Failed to copy " + overlaySrc + L" -> " + installDir + L"\\cronqw.exe (Win32 err=" + std::to_wstring(copyErr) + L").";
        PostLog(L"ERROR: " + errMsg);
        PostProgress(100, L"Install failed (err=" + std::to_wstring(copyErr) + L").");
        SendJsonToUi("{\"type\":\"installError\",\"text\":\"" + JsonEscape(Narrow(errMsg)) + "\"}");
        SendJsonToUi("{\"type\":\"done\"}");
        g_busy.store(false);
        return;
    }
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
    }

    PostProgress(72, L"[5/7] Applying configuration (preserving saved preferences)...");
    ApplyInstallDefaultsPreservingUser(lowEnd, installDir);

    PostProgress(85, L"[6/7] Updating Desktop & Start Menu shortcuts...");
    if (shortcuts) {
        std::wstring iconPath = FileExists(SelfDir() + L"\\..\\..\\assets\\toolkit.ico")
                                    ? (SelfDir() + L"\\..\\..\\assets\\toolkit.ico")
                                    : FileExists(SelfDir() + L"\\..\\..\\..\\assets\\toolkit.ico")
                                          ? (SelfDir() + L"\\..\\..\\..\\assets\\toolkit.ico")
                                          : (installDir + L"\\cronqw.exe");
        RunPowerShell(
            L"$ws = New-Object -ComObject WScript.Shell; "
            L"$links = @(\"$env:USERPROFILE\\OneDrive\\Desktop\\SRIRAMGANDHI'S TOOLKIT.lnk\","
            L"\"$env:USERPROFILE\\Desktop\\SRIRAMGANDHI'S TOOLKIT.lnk\","
            L"\"$env:APPDATA\\Microsoft\\Windows\\Start Menu\\Programs\\Cronq.lnk\"); "
            L"foreach ($l in $links) { $d = Split-Path $l -Parent; if (Test-Path $d) { "
            L"$s = $ws.CreateShortcut($l); $s.TargetPath = " + PsQuote(installDir + L"\\cronqw.exe") + L"; "
            L"$s.WorkingDirectory = " + PsQuote(installDir) + L"; $s.IconLocation = " + PsQuote(iconPath + L",0") + L"; $s.Save(); "
            L"$b = [IO.File]::ReadAllBytes($l); $b[0x15] = $b[0x15] -bor 0x20; [IO.File]::WriteAllBytes($l, $b) } }");
        PostLog(L"Shortcuts updated (Run as Administrator).");
    }

    PostProgress(95, L"[7/7] Starting CronqSvc watchdog...");
    if (autoStart) {
        std::wstring binArg = L"\"" + installDir + L"\\cronqsvc.exe\"";
        RunPowerShell(
            L"if (Get-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue) { sc.exe delete CronqSvc | Out-Null; Start-Sleep -Milliseconds 500 }; "
            L"New-Service -Name 'CronqSvc' -BinaryPathName " + PsQuote(binArg) + L" -DisplayName 'Cronq Watchdog Service' -StartupType Automatic | Out-Null; "
            L"sc.exe failure CronqSvc reset= 0 actions= restart/1000/restart/1000/restart/1000 | Out-Null; "
            L"Start-Service -Name 'CronqSvc'");
        PostLog(L"CronqSvc started (LocalSystem, Automatic).");
    } else {
        ShellExecuteW(nullptr, L"open", (installDir + L"\\cronqw.exe").c_str(), L"--supervise", installDir.c_str(), SW_HIDE);
    }

    GitCommitInfo latest = downloadedRel.ok ? downloadedRel : FetchLatestGitInfo();
    if (latest.ok) {
        if (latest.isRelease && !latest.tag.empty()) WriteStoredReleaseTag(latest.tag);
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
        PostLog(L"Latest GitHub Release: " + Widen(info.tag) + L" (" + Widen(info.date) + L")");
        PostProgress(40, L"Downloading release " + Widen(info.tag) + L"...");
        std::wstring extractedDir;
        if (!DownloadAndExtractRelease(info, &extractedDir)) {
            SendJsonToUi("{\"type\":\"installError\",\"text\":\"Failed to download/extract GitHub Release " + JsonEscape(info.tag) + ".\"}");
            PostProgress(100, L"Release download failed.");
            SendSysInfo();
            SendJsonToUi("{\"type\":\"done\"}");
            g_busy.store(false);
            return;
        }
        PostProgress(65, L"Stopping running overlay & installing release binaries...");
        RunPowerShell(L"Stop-Service -Name 'CronqSvc' -Force -ErrorAction SilentlyContinue");
        if (FileExists(installDir + L"\\cronq.exe")) RunProcessWait(installDir + L"\\cronq.exe", L"kill");
        for (int i = 0; i < 10 && (IsProcessRunningByName(L"cronqw.exe") || IsProcessRunningByName(L"cronqsvc.exe")); ++i) Sleep(400);
        if (DirExists(extractedDir + L"\\ui")) CopyDirFiles(extractedDir + L"\\ui", installDir + L"\\ui");
        if (FileExists(extractedDir + L"\\ui\\launcher.html") && DirExists(SelfDir() + L"\\ui")) {
            SafeReplaceFile(extractedDir + L"\\ui\\launcher.html", SelfDir() + L"\\ui\\launcher.html", nullptr);
        }
        DWORD copyErr = 0;
        std::wstring overlaySrc = FileExists(extractedDir + L"\\cronqw_uia.exe") ? (extractedDir + L"\\cronqw_uia.exe") : (extractedDir + L"\\cronqw.exe");
        bool okMain = SafeReplaceFile(overlaySrc, installDir + L"\\cronqw.exe", &copyErr);
        SafeReplaceFile(extractedDir + L"\\cronq.exe", installDir + L"\\cronq.exe", nullptr);
        SafeReplaceFile(extractedDir + L"\\cronqsvc.exe", installDir + L"\\cronqsvc.exe", nullptr);
        SafeReplaceFile(extractedDir + L"\\cronq_dx_hook.dll", installDir + L"\\cronq_dx_hook.dll", nullptr);
        SafeReplaceFile(extractedDir + L"\\WebView2Loader.dll", installDir + L"\\WebView2Loader.dll", nullptr);
        if (!okMain) {
            std::wstring errMsg = L"Release downloaded, but failed replacing cronqw.exe (Win32 err=" + std::to_wstring(copyErr) + L").";
            PostLog(L"ERROR: " + errMsg);
            SendJsonToUi("{\"type\":\"installError\",\"text\":\"" + JsonEscape(Narrow(errMsg)) + "\"}");
            PostProgress(100, L"Release install failed.");
        } else {
            RunPowerShell(
                L"$c = Get-ChildItem Cert:\\LocalMachine\\My -CodeSigningCert | Where-Object { $_.Subject -eq 'CN=Cronq Local Development' } | Select-Object -First 1; "
                L"if ($c) { Set-AuthenticodeSignature -FilePath " + PsQuote(installDir + L"\\cronqw.exe") + L" -Certificate $c | Out-Null; "
                L"Set-AuthenticodeSignature -FilePath " + PsQuote(installDir + L"\\cronqsvc.exe") + L" -Certificate $c | Out-Null; "
                L"Set-AuthenticodeSignature -FilePath " + PsQuote(installDir + L"\\cronq_dx_hook.dll") + L" -Certificate $c | Out-Null }; "
                L"Start-Service -Name 'CronqSvc' -ErrorAction SilentlyContinue");
            WriteStoredReleaseTag(info.tag);
            SendGitCommitToUi(info, false);
            PostLog(L"Updated to GitHub Release " + Widen(info.tag) + L"!");
            PostProgress(100, L"Updated to " + Widen(info.tag) + L"!");
        }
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
    if (DownloadFile(L"codeload.github.com", L"/SriramGandhiS/cronqai/zip/refs/heads/main", zipPath)) {
        PostProgress(88, L"Extracting UI assets...");
        DWORD psRc = RunPowerShell(
            L"$ErrorActionPreference = 'Stop'; "
            L"$ex = Join-Path $env:TEMP 'cronqai_upd'; Remove-Item $ex -Recurse -Force -ErrorAction SilentlyContinue; "
            L"Expand-Archive -Path " + PsQuote(zipPath) + L" -DestinationPath $ex -Force; "
            L"$ui = Join-Path $ex 'cronqai-main\\windows\\ui\\*'; "
            L"if (Test-Path " + PsQuote(installDir + L"\\ui") + L") { Copy-Item $ui " + PsQuote(installDir + L"\\ui\\") + L" -Recurse -Force }; "
            L"if (Test-Path " + PsQuote(SelfDir() + L"\\ui") + L") { Copy-Item (Join-Path $ex 'cronqai-main\\windows\\ui\\launcher.html') " + PsQuote(SelfDir() + L"\\ui\\launcher.html") + L" -Force }; "
            L"Remove-Item $ex -Recurse -Force -ErrorAction SilentlyContinue");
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
    wchar_t localApp[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    std::wstring logDir = std::wstring(localApp) + L"\\Cronq";
    std::string tail;
    auto readTail = [&](const std::wstring& path, size_t maxBytes) {
        std::ifstream f(path);
        if (!f.is_open()) return std::string();
        std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (all.size() > maxBytes) all = all.substr(all.size() - maxBytes);
        return all;
    };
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
    if (!crashTxt.empty()) tail += "=== crash.log ===\n" + crashTxt + "\n";
    if (!cronqTxt.empty()) tail += "=== cronq.log ===\n" + cronqTxt + "\n";
    SendJsonToUi("{\"type\":\"crashReport\",\"hasError\":" + std::string(hasError ? "true" : "false") +
                 ",\"summary\":\"" + JsonEscape(summary) + "\",\"tail\":\"" + JsonEscape(tail) + "\"}");
}

void HandleWebMessage(const std::string& json) {
    std::map<std::string, std::string> fields;
    if (!cronq::json::ParseFlat(json, &fields)) return;
    std::string type = fields["type"];
    if (type == "init") {
        SendSysInfo();
        SendCurrentConfig(g_sys.existingDir.empty() ? L"C:\\Program Files\\Cronq" : g_sys.existingDir);
        SendCrashReport();
        std::wstring existingDir = g_sys.existingDir;
        std::thread([existingDir]() {
            GitCommitInfo info = FetchLatestGitInfo();
            if (info.ok) {
                SendGitCommitToUi(info, IsUpdateAvailable(existingDir, info));
            } else {
                SendJsonToUi("{\"type\":\"gitInfo\",\"text\":\"Offline / unreachable\",\"sha\":\"\",\"message\":\"Could not reach api.github.com\",\"updateAvailable\":false}");
            }
        }).detach();
    } else if (type == "saveSettings") {
        std::wstring dir = Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        bool ok = ApplyLauncherConfig(fields["lowEnd"] == "true", fields["opacity"], fields["corner"], fields["mode"],
                                      fields["keyMode"], fields["speed"], dir, fields["dxTargets"],
                                      fields["hkToggle"], fields["hkMode"], fields["hkGhost"],
                                      fields["hkSnap"], fields["hkWriter"], fields["hkShield"] != "false");
        if (ok) PostLog(L"Saved & hot-reloaded config.ini.");
        SendJsonToUi(ok ? "{\"type\":\"saved\"}" : "{\"type\":\"saveError\"}");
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
        std::wstring dir = Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        bool a = fields["autoStart"] != "false";
        bool u = fields["uiAccess"] != "false";
        bool l = fields["lowEnd"] == "true";
        bool s = fields["shortcuts"] != "false";
        g_busy.store(true);
        g_startTick = GetTickCount64();
        std::thread(RunInstallWorker, dir, a, u, l, s).detach();
    } else if (type == "updateGit" && !g_busy.load()) {
        std::wstring dir = Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        g_busy.store(true);
        g_startTick = GetTickCount64();
        std::thread(RunGitHubUpdateWorker, dir).detach();
    } else if (type == "openUrl") {
        std::wstring url = Widen(fields["url"]);
        OpenExternalUrl(url);
    } else if (type == "getLogs") {
        SendCrashReport();
        PostLog(L"Logs refreshed.");
    } else if (type == "launch") {
        std::wstring dir = Widen(fields["dir"]);
        if (dir.empty()) dir = L"C:\\Program Files\\Cronq";
        std::wstring exe = dir + L"\\cronqw.exe";
        if (FileExists(exe)) {
            INT_PTR rc = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(), L"--show", dir.c_str(), SW_HIDE));
            if (rc > 32) PostLog(L"Launched " + exe);
            else PostLog(L"ERROR: Failed to launch " + exe + L" (code " + std::to_wstring(rc) + L").");
        } else {
            PostLog(L"Not installed yet — click Install / Repair first.");
        }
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

    wchar_t localApp[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
    std::wstring udf = std::wstring(localApp) + L"\\cronq\\launcher-wv";
    CreateDirectoryW((std::wstring(localApp) + L"\\cronq").c_str(), nullptr);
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
        case WM_DESTROY:
            if (g_controller) g_controller->Close();
            g_webview.Reset();
            g_controller.Reset();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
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
    CoUninitialize();
    return 0;
}
