#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "license_gate.h"

#include <windows.h>
#include <bcrypt.h>
#include <softpub.h>
#include <wincrypt.h>
#include <winioctl.h>
#include <wintrust.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

#include "jsonlite.h"
#include "obf_str.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "wintrust.lib")

#ifndef CRONQ_MASTER_OVERRIDE_HASH
#define CRONQ_MASTER_OVERRIDE_HASH ""
#endif

namespace cronq {
namespace license_gate {
namespace {

std::string EntropyStr() { return OBF_STR("CronqLicenseV1"); }

std::string NarrowLocal(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], n, nullptr, nullptr);
    return out;
}

std::wstring WidenLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

bool FileExistsLocal(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

void EnsureDirTree(const std::wstring& path) {
    if (path.empty()) return;
    DWORD a = GetFileAttributesW(path.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return;
    size_t pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) EnsureDirTree(path.substr(0, pos));
    CreateDirectoryW(path.c_str(), nullptr);
}

std::wstring EnvW(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (!n || n >= sizeof(buf) / sizeof(buf[0])) return {};
    return std::wstring(buf, n);
}

std::string BytesToHex(const unsigned char* bytes, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(bytes[i] >> 4) & 0xF]);
        out.push_back(kHex[bytes[i] & 0xF]);
    }
    return out;
}

bool HexToBytes(const std::string& hex, std::vector<unsigned char>* out) {
    if (!out || (hex.size() % 2) != 0) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out->clear();
    out->reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out->push_back(static_cast<unsigned char>((hi << 4) | lo));
    }
    return true;
}

void SkipWs(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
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

bool ReadJsonStringAt(const std::string& s, size_t& i, std::string* out) {
    SkipWs(s, i);
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    std::string val;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') {
            *out = val;
            return true;
        }
        if (c == '\\' && i < s.size()) {
            char e = s[i++];
            if (e == '"' || e == '\\' || e == '/') val.push_back(e);
            else if (e == 'n') val.push_back('\n');
            else if (e == 'r') {}
            else if (e == 't') val.push_back('\t');
            else if (e == 'u') {
                unsigned cp = 0;
                if (ParseHex4(s, i, &cp)) {
                    i += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        unsigned lo = 0;
                        if (ParseHex4(s, i + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            i += 6;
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

bool SkipJsonValue(const std::string& s, size_t& i) {
    SkipWs(s, i);
    if (i >= s.size()) return false;
    if (s[i] == '"') {
        std::string dummy;
        return ReadJsonStringAt(s, i, &dummy);
    }
    if (s[i] == '{' || s[i] == '[') {
        char open = s[i++], close = (open == '{') ? '}' : ']';
        int depth = 1;
        while (i < s.size() && depth > 0) {
            if (s[i] == '"') {
                std::string dummy;
                if (!ReadJsonStringAt(s, i, &dummy)) return false;
                continue;
            }
            if (s[i] == open) ++depth;
            else if (s[i] == close) --depth;
            ++i;
        }
        return depth == 0;
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') ++i;
    return true;
}

bool ReadJsonStringArrayAt(const std::string& s, size_t& i, std::vector<std::string>* out) {
    SkipWs(s, i);
    if (i >= s.size() || s[i] != '[') return false;
    ++i;
    out->clear();
    SkipWs(s, i);
    if (i < s.size() && s[i] == ']') { ++i; return true; }
    while (i < s.size()) {
        std::string item;
        if (!ReadJsonStringAt(s, i, &item)) return false;
        std::string norm = ToLowerHex(item);
        if (!norm.empty()) out->push_back(norm);
        SkipWs(s, i);
        if (i < s.size() && s[i] == ',') { ++i; continue; }
        if (i < s.size() && s[i] == ']') { ++i; return true; }
        return false;
    }
    return false;
}

std::string ReadMachineGuid() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", 0,
                      KEY_READ | KEY_WOW64_64KEY, &hk) != ERROR_SUCCESS) return {};
    wchar_t buf[128]{};
    DWORD sz = sizeof(buf), type = 0;
    LONG rc = RegQueryValueExW(hk, L"MachineGuid", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS || buf[0] == L'\0') return {};
    return NormalizeInput(NarrowLocal(buf));
}

std::string ReadSmbiosUuid() {
    UINT needed = GetSystemFirmwareTable('RSMB', 0, nullptr, 0);
    if (needed < 24 || needed > 1024u * 1024u) return {};
    std::vector<BYTE> buf(needed);
    if (GetSystemFirmwareTable('RSMB', 0, buf.data(), needed) != needed) return {};
    size_t offset = 8;
    while (offset + 4 <= buf.size()) {
        BYTE type = buf[offset];
        BYTE len = buf[offset + 1];
        if (len < 4 || offset + len > buf.size()) break;
        if (type == 1 && len >= 24) {
            const BYTE* u = buf.data() + offset + 8;
            char out[40];
            snprintf(out, sizeof(out),
                     "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                     u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6],
                     u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
            return out;
        }
        size_t next = offset + len;
        while (next + 1 < buf.size() && !(buf[next] == 0 && buf[next + 1] == 0)) ++next;
        offset = next + 2;
    }
    return {};
}

std::string ReadPrimaryDiskSerial() {
    HANDLE h = CreateFileW(L"\\\\.\\PhysicalDrive0", 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        BYTE outBuf[1024]{};
        DWORD returned = 0;
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                            outBuf, sizeof(outBuf), &returned, nullptr) &&
            returned >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(outBuf);
            if (desc->SerialNumberOffset != 0 && desc->SerialNumberOffset < returned) {
                std::string raw(reinterpret_cast<const char*>(outBuf + desc->SerialNumberOffset));
                CloseHandle(h);
                std::string norm = NormalizeInput(raw);
                if (!norm.empty()) return norm;
            }
        }
        CloseHandle(h);
    }
    DWORD volSerial = 0;
    if (GetVolumeInformationW(L"C:\\", nullptr, 0, &volSerial, nullptr, nullptr, nullptr, 0)) {
        char buf[16];
        snprintf(buf, sizeof(buf), "VOL-%08lX", static_cast<unsigned long>(volSerial));
        return buf;
    }
    return {};
}

int MonthFromAbbrev(const std::string& m) {
    static const char* kMonths[12] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    for (int i = 0; i < 12; ++i) {
        if (_stricmp(m.c_str(), kMonths[i]) == 0) return i + 1;
    }
    return 0;
}

int64_t FileTimeToUnix(const FILETIME& ft) {
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (uli.QuadPart < kEpochDiff) return 0;
    return static_cast<int64_t>((uli.QuadPart - kEpochDiff) / 10000000ULL);
}

bool WriteAllBytes(const std::wstring& path, const void* data, size_t len) {
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) EnsureDirTree(path.substr(0, slash));
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr) && written == len;
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool ReadAllBytes(const std::wstring& path, std::vector<BYTE>* out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out->resize(static_cast<size_t>(sz.QuadPart));
    DWORD read = 0;
    bool ok = ReadFile(h, out->data(), static_cast<DWORD>(out->size()), &read, nullptr) && read == out->size();
    CloseHandle(h);
    return ok;
}

bool ParseInt64(const std::string& s, int64_t* out) {
    if (s.empty() || !out) return false;
    char* end = nullptr;
    long long v = _strtoi64(s.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    *out = static_cast<int64_t>(v);
    return true;
}

std::wstring ResolveExeDir(const std::wstring& overrideDir) {
    return overrideDir.empty() ? SelfDir() : overrideDir;
}

}  // namespace

std::wstring SelfExePath() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (!n || n >= 32768) return {};
    return std::wstring(buf, n);
}

std::wstring SelfDir() {
    std::wstring s = SelfExePath();
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : s.substr(0, slash);
}

bool IsPortableMode(const std::wstring& exeDirOverride) {
    std::wstring dir = ResolveExeDir(exeDirOverride);
    return !dir.empty() && FileExistsLocal(dir + L"\\portable.flag");
}

std::wstring PortableDataDir(const std::wstring& exeDirOverride) {
    std::wstring dir = ResolveExeDir(exeDirOverride) + L"\\data";
    EnsureDirTree(dir);
    return dir;
}

std::wstring LicenseDir(const std::wstring& exeDirOverride) {
    if (IsPortableMode(exeDirOverride)) return PortableDataDir(exeDirOverride);
    std::wstring progData = EnvW(L"ProgramData");
    if (!progData.empty()) {
        std::wstring d = progData + L"\\Cronq";
        EnsureDirTree(d);
        std::wstring probe = d + L"\\.probe";
        HANDLE hp = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (hp != INVALID_HANDLE_VALUE) {
            CloseHandle(hp);
            return d;
        }
        // If directory already exists with files (e.g. written by Admin/SYSTEM), still read from it cleanly.
        DWORD a = GetFileAttributesW(d.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
            (FileExistsLocal(d + OBF_WSTR(L"\\license.dat")) ||
             FileExistsLocal(d + OBF_WSTR(L"\\.active_session")) ||
             FileExistsLocal(d + OBF_WSTR(L"\\session.key")))) {
            return d;
        }
    }
    std::wstring local = EnvW(L"LOCALAPPDATA");
    std::wstring fallback = (local.empty() ? L"." : local) + L"\\cronq";
    EnsureDirTree(fallback);
    return fallback;
}

std::wstring LicenseFilePath(const std::wstring& exeDirOverride) {
    return LicenseDir(exeDirOverride) + L"\\" + OBF_WSTR(L"license.dat");
}

std::wstring SessionKeyFilePath(const std::wstring& exeDirOverride) {
    return LicenseDir(exeDirOverride) + L"\\" + OBF_WSTR(L"session.key");
}

std::wstring ActiveSessionFilePath(const std::wstring& exeDirOverride) {
    return LicenseDir(exeDirOverride) + L"\\" + OBF_WSTR(L".active_session");
}

std::wstring UsedNoncesFilePath(const std::wstring& exeDirOverride) {
    if (IsPortableMode(exeDirOverride)) return PortableDataDir(exeDirOverride) + L"\\" + OBF_WSTR(L"used_nonces.txt");
    std::wstring local = EnvW(L"LOCALAPPDATA");
    std::wstring dir = (local.empty() ? L"." : local) + L"\\cronq";
    EnsureDirTree(dir);
    return dir + L"\\" + OBF_WSTR(L"used_nonces.txt");
}

std::string NormalizeInput(const std::string& raw) {
    size_t b = 0, e = raw.size();
    while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    std::string out = raw.substr(b, e - b);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::string ToLowerHex(const std::string& raw) {
    size_t b = 0, e = raw.size();
    while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    std::string out = raw.substr(b, e - b);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool ConstantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

int CompareSemver(const std::string& aRaw, const std::string& bRaw) {
    auto parse = [](const std::string& s, int out[3]) {
        out[0] = out[1] = out[2] = 0;
        size_t i = 0;
        if (i < s.size() && (s[i] == 'v' || s[i] == 'V')) ++i;
        for (int p = 0; p < 3 && i < s.size(); ++p) {
            int val = 0;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
                val = val * 10 + (s[i] - '0');
                ++i;
            }
            out[p] = val;
            if (i < s.size() && s[i] == '.') ++i;
            else break;
        }
    };
    int va[3], vb[3];
    parse(aRaw, va);
    parse(bRaw, vb);
    for (int i = 0; i < 3; ++i) {
        if (va[i] < vb[i]) return -1;
        if (va[i] > vb[i]) return 1;
    }
    return 0;
}

int64_t UnixNowUtc() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToUnix(ft);
}

bool ParseHttpDateUtc(const std::string& httpDate, int64_t* outUnixUtc) {
    if (!outUnixUtc || httpDate.empty()) return false;
    // Standard IMF-fixdate: "Sat, 19 Dec 2026 09:05:12 GMT"
    char monStr[8]{};
    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    size_t comma = httpDate.find(',');
    const char* p = (comma == std::string::npos) ? httpDate.c_str() : (httpDate.c_str() + comma + 1);
    while (*p == ' ' || *p == '\t') ++p;
    if (sscanf(p, "%d %3s %d %d:%d:%d", &day, monStr, &year, &hour, &min, &sec) != 6) return false;
    int mon = MonthFromAbbrev(monStr);
    if (mon < 1 || mon > 12 || day < 1 || day > 31 || year < 1970 || hour > 23 || min > 59 || sec > 60) return false;
    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(year);
    st.wMonth = static_cast<WORD>(mon);
    st.wDay = static_cast<WORD>(day);
    st.wHour = static_cast<WORD>(hour);
    st.wMinute = static_cast<WORD>(min);
    st.wSecond = static_cast<WORD>(sec == 60 ? 59 : sec);
    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return false;
    *outUnixUtc = FileTimeToUnix(ft);
    return *outUnixUtc > 0;
}

std::string Sha256BytesHex(const void* data, size_t size) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    unsigned char digest[32]{};
    NTSTATUS st = BCryptHash(alg, nullptr, 0,
                             static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size),
                             digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    return st == 0 ? BytesToHex(digest, sizeof(digest)) : std::string();
}

std::string Sha256Hex(const std::string& text) {
    return Sha256BytesHex(text.data(), text.size());
}

std::string Sha256FileHex(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        CloseHandle(h);
        return {};
    }
    DWORD objLen = 0, cbData = 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
    std::vector<BYTE> obj(objLen);
    std::string hex;
    if (BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) == 0) {
        BYTE buf[65536];
        DWORD read = 0;
        bool ok = true;
        while (ReadFile(h, buf, sizeof(buf), &read, nullptr) && read > 0) {
            if (BCryptHashData(hash, buf, read, 0) != 0) { ok = false; break; }
        }
        unsigned char digest[32]{};
        if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
            hex = BytesToHex(digest, sizeof(digest));
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(h);
    return hex;
}

std::string HmacSha256Hex(const std::string& key, const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) return {};
    unsigned char digest[32]{};
    NTSTATUS st = BCryptHash(alg,
                             reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())), static_cast<ULONG>(key.size()),
                             reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()),
                             digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    return st == 0 ? BytesToHex(digest, sizeof(digest)) : std::string();
}

std::string RandomHex(size_t numBytes) {
    std::vector<unsigned char> buf(numBytes);
    if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return {};
    }
    return BytesToHex(buf.data(), buf.size());
}

std::string ComputeHwidHash() {
    std::string combined = ReadMachineGuid() + "|" + ReadSmbiosUuid() + "|" + ReadPrimaryDiskSerial();
    return Sha256Hex(combined);
}

bool ParseManifestJson(const std::string& body, Manifest* out) {
    if (!out || body.empty()) return false;
    Manifest m;
    size_t i = 0;
    SkipWs(body, i);
    if (i >= body.size() || body[i] != '{') return false;
    ++i;
    while (i < body.size()) {
        SkipWs(body, i);
        if (i < body.size() && body[i] == '}') {
            ++i;
            SkipWs(body, i);
            if (i != body.size()) return false;
            m.parsed = true;
            *out = std::move(m);
            return true;
        }
        std::string key;
        if (!ReadJsonStringAt(body, i, &key)) return false;
        SkipWs(body, i);
        if (i >= body.size() || body[i] != ':') return false;
        ++i;
        SkipWs(body, i);
        if (key == "latest_version") { if (!ReadJsonStringAt(body, i, &m.latestVersion)) return false; }
        else if (key == "min_version") { if (!ReadJsonStringAt(body, i, &m.minVersion)) return false; }
        else if (key == "lock_message") { if (!ReadJsonStringAt(body, i, &m.lockMessage)) return false; }
        else if (key == "download_url") { if (!ReadJsonStringAt(body, i, &m.downloadUrl)) return false; }
        else if (key == "sha256") { std::string v; if (!ReadJsonStringAt(body, i, &v)) return false; m.sha256 = ToLowerHex(v); }
        else if (key == "portable_download_url") { if (!ReadJsonStringAt(body, i, &m.portableDownloadUrl)) return false; }
        else if (key == "portable_sha256") { std::string v; if (!ReadJsonStringAt(body, i, &v)) return false; m.portableSha256 = ToLowerHex(v); }
        else if (key == OBF_STR("global_lock")) {
            if (body.compare(i, 4, "true") == 0) { m.globalLock = true; i += 4; }
            else if (body.compare(i, 5, "false") == 0) { m.globalLock = false; i += 5; }
            else return false;
        }
        else if (key == OBF_STR("allowed_keys")) { if (!ReadJsonStringArrayAt(body, i, &m.allowedKeys)) return false; }
        else if (key == OBF_STR("revoked_hwids")) { if (!ReadJsonStringArrayAt(body, i, &m.revokedHwids)) return false; }
        else if (key == OBF_STR("override_hashes")) { if (!ReadJsonStringArrayAt(body, i, &m.overrideHashes)) return false; }
        else if (key == OBF_STR("admin_hwids")) { if (!ReadJsonStringArrayAt(body, i, &m.adminHwids)) return false; }
        else { if (!SkipJsonValue(body, i)) return false; }
        SkipWs(body, i);
        if (i < body.size() && body[i] == ',') { ++i; continue; }
        if (i < body.size() && body[i] == '}') {
            ++i;
            SkipWs(body, i);
            if (i != body.size()) return false;
            m.parsed = true;
            *out = std::move(m);
            return true;
        }
        return false;
    }
    return false;
}

bool ContainsHash(const std::vector<std::string>& list, const std::string& candidate) {
    if (candidate.empty()) return false;
    std::string target = ToLowerHex(candidate);
    for (const auto& item : list) {
        if (ConstantTimeEquals(ToLowerHex(item), target)) return true;
    }
    return false;
}

bool MatchesOverrideHash(const std::string& sha256Hex, const std::vector<std::string>& extraOverrideHashes) {
    std::string candidate = ToLowerHex(sha256Hex);
    if (candidate.size() != 64) return false;
    std::string compiled = ToLowerHex(OBF_STR(CRONQ_MASTER_OVERRIDE_HASH));
    if (compiled.size() == 64 && ConstantTimeEquals(candidate, compiled)) return true;
    return ContainsHash(extraOverrideHashes, candidate);
}

std::string EnsureContactSuffix(const std::string& msg) {
    if (msg.find(kAdminContact) != std::string::npos) return msg;
    if (msg.empty()) return std::string("Contact Admin for newer keys: ") + kAdminContact;
    return msg + " Contact Admin for newer keys: " + kAdminContact;
}

bool DpapiEncryptToFile(const std::wstring& path, const std::string& plaintext, bool localMachine) {
    std::string ent = EntropyStr();
    DATA_BLOB in{}, entropy{}, out{};
    in.cbData = static_cast<DWORD>(plaintext.size());
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    entropy.cbData = static_cast<DWORD>(ent.size());
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(ent.data()));
    DWORD flags = CRYPTPROTECT_UI_FORBIDDEN | (localMachine ? CRYPTPROTECT_LOCAL_MACHINE : 0);
    if (!CryptProtectData(&in, L"Cronq", &entropy, nullptr, nullptr, flags, &out)) return false;
    bool ok = WriteAllBytes(path, out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok;
}

bool DpapiDecryptFromFile(const std::wstring& path, std::string* outPlaintext, bool localMachine) {
    if (!outPlaintext) return false;
    std::vector<BYTE> cipher;
    if (!ReadAllBytes(path, &cipher) || cipher.empty()) return false;
    std::string ent = EntropyStr();
    DATA_BLOB in{}, entropy{}, out{};
    in.cbData = static_cast<DWORD>(cipher.size());
    in.pbData = cipher.data();
    entropy.cbData = static_cast<DWORD>(ent.size());
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(ent.data()));
    DWORD flags = CRYPTPROTECT_UI_FORBIDDEN | (localMachine ? CRYPTPROTECT_LOCAL_MACHINE : 0);
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, flags, &out)) return false;
    outPlaintext->assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return true;
}

bool LoadLicense(LicenseRecord* out, const std::wstring& exeDirOverride) {
    if (!out) return false;
    *out = LicenseRecord{};
    bool lm = !IsPortableMode(exeDirOverride);
    std::string plain;
    if (!DpapiDecryptFromFile(LicenseFilePath(exeDirOverride), &plain, lm)) return false;
    std::map<std::string, std::string> f;
    if (!json::ParseFlat(plain, &f)) return false;
    out->hwidHash = ToLowerHex(f["hwid"]);
    out->keyHash = ToLowerHex(f["keyHash"]);
    ParseInt64(f["firstUtc"], &out->firstUtc);
    ParseInt64(f["lastUtc"], &out->lastUtc);
    ParseInt64(f["expiresUtc"], &out->expiresUtc);
    out->isOverride = (f["override"] == "true");
    out->valid = (!out->hwidHash.empty() && out->firstUtc > 0 && out->expiresUtc > 0);
    return out->valid;
}

bool SaveLicense(const LicenseRecord& rec, const std::wstring& exeDirOverride) {
    bool lm = !IsPortableMode(exeDirOverride);
    std::string plain = "{\"hwid\":\"" + json::Escape(rec.hwidHash) +
                        "\",\"keyHash\":\"" + json::Escape(rec.keyHash) +
                        "\",\"firstUtc\":" + std::to_string(rec.firstUtc) +
                        ",\"lastUtc\":" + std::to_string(rec.lastUtc) +
                        ",\"expiresUtc\":" + std::to_string(rec.expiresUtc) +
                        ",\"override\":" + (rec.isOverride ? "true" : "false") + "}";
    return DpapiEncryptToFile(LicenseFilePath(exeDirOverride), plain, lm);
}

GateResult EvaluateGate(const Manifest& manifest,
                        bool manifestFetched,
                        const std::string& localVersion,
                        const std::string& hwidHash,
                        const std::string& userInputKeyOrOverride,
                        int64_t utcNow,
                        const LicenseRecord& storedLicense,
                        bool* outShouldSaveLicense,
                        LicenseRecord* outNewLicense) {
    if (outShouldSaveLicense) *outShouldSaveLicense = false;
    GateResult res;
    std::string normInput = NormalizeInput(userInputKeyOrOverride);
    std::string inputHash = normInput.empty() ? std::string() : Sha256Hex(normInput);

    // 1. Master Override first — works offline and even under global_lock: true without mutating disk.
    // Only trust manifest-supplied override hashes when manifestFetched is true.
    const std::vector<std::string> emptyOverrides;
    const auto& activeOverrides = manifestFetched ? manifest.overrideHashes : emptyOverrides;
    if (!inputHash.empty() && MatchesOverrideHash(inputHash, activeOverrides)) {
        res.code = GateCode::Allowed;
        res.allowed = true;
        res.usedOverride = true;
        res.expiresUtc = utcNow + kTrialSeconds;
        res.message = "Master override accepted.";
        return res;
    }

    // 2. Admin HWID allowlist.
    if (manifestFetched && ContainsHash(manifest.adminHwids, hwidHash)) {
        res.code = GateCode::Allowed;
        res.allowed = true;
        res.isAdminHwid = true;
        res.expiresUtc = utcNow + kTrialSeconds;
        res.message = "Admin device verified.";
        return res;
    }

    // 3. Global lock, minimum version, and revoked HWID checks when manifest was fetched.
    if (manifestFetched) {
        if (manifest.globalLock) {
            res.code = GateCode::GlobalLock;
            res.message = EnsureContactSuffix(manifest.lockMessage.empty()
                                                  ? "Cronq is temporarily locked by the administrator."
                                                  : manifest.lockMessage);
            return res;
        }
        if (!manifest.minVersion.empty() && CompareSemver(localVersion, manifest.minVersion) < 0) {
            res.code = GateCode::MinVersion;
            res.message = EnsureContactSuffix("Update required (minimum version " + manifest.minVersion +
                                              ", installed " + localVersion + ").");
            return res;
        }
        if (ContainsHash(manifest.revokedHwids, hwidHash)) {
            res.code = GateCode::Revoked;
            res.message = EnsureContactSuffix("This device HWID has been revoked.");
            return res;
        }
    }

    // 4. Existing valid DPAPI lease bound to this HWID.
    const bool licenseMatchesHwid = storedLicense.valid && ConstantTimeEquals(storedLicense.hwidHash, ToLowerHex(hwidHash));
    const bool clockOk = (storedLicense.lastUtc == 0 || utcNow + 300 >= storedLicense.lastUtc);
    const bool withinLease = licenseMatchesHwid && clockOk && utcNow <= storedLicense.expiresUtc;
    const bool keyStillAllowed = !manifestFetched ||
                                 ContainsHash(manifest.allowedKeys, storedLicense.keyHash);

    if (withinLease && manifestFetched && keyStillAllowed) {
        res.code = GateCode::Allowed;
        res.allowed = true;
        res.expiresUtc = storedLicense.expiresUtc;
        res.message = "License valid.";
        if (outShouldSaveLicense && outNewLicense) {
            *outNewLicense = storedLicense;
            outNewLicense->lastUtc = utcNow;
            *outShouldSaveLicense = true;
        }
        return res;
    }

    // 5. 24-hour offline grace on an already-activated valid lease if manifest fetch failed.
    if (!manifestFetched) {
        if (licenseMatchesHwid && !clockOk) {
            res.code = GateCode::ClockError;
            res.message = EnsureContactSuffix("System clock appears to have moved backward. Restore your PC date/time or reconnect to verify your license.");
            return res;
        }
        if (withinLease && utcNow - storedLicense.lastUtc <= kOfflineGraceSeconds) {
            res.code = GateCode::Allowed;
            res.allowed = true;
            res.usedOfflineGrace = true;
            res.expiresUtc = storedLicense.expiresUtc;
            res.message = "Offline grace active (manifest unreachable).";
            return res;
        }
        if (licenseMatchesHwid && utcNow > storedLicense.expiresUtc) {
            res.code = GateCode::Expired;
            res.message = EnsureContactSuffix("Your 14-day license has expired.");
            return res;
        }
        res.code = GateCode::NetworkError;
        res.message = EnsureContactSuffix("Could not reach manifest.json. Check your internet connection and retry.");
        return res;
    }

    // 6. New key activation against manifest.allowed_keys (14-day UTC trial from first activation).
    if (!inputHash.empty() && ContainsHash(manifest.allowedKeys, inputHash)) {
        LicenseRecord rec;
        rec.valid = true;
        rec.hwidHash = ToLowerHex(hwidHash);
        rec.keyHash = inputHash;
        rec.firstUtc = utcNow;
        rec.lastUtc = utcNow;
        rec.expiresUtc = utcNow + kTrialSeconds;
        rec.isOverride = false;
        if (outShouldSaveLicense && outNewLicense) {
            *outNewLicense = rec;
            *outShouldSaveLicense = true;
        }
        res.code = GateCode::Allowed;
        res.allowed = true;
        res.expiresUtc = rec.expiresUtc;
        res.message = "Key activated for 14 days.";
        return res;
    }

    if (licenseMatchesHwid && utcNow > storedLicense.expiresUtc) {
        res.code = GateCode::Expired;
        res.message = EnsureContactSuffix("Your 14-day license has expired.");
        return res;
    }
    res.code = GateCode::NeedKey;
    res.message = EnsureContactSuffix(normInput.empty()
                                          ? "Enter your Cronq license key to activate."
                                          : "Invalid or revoked license key.");
    return res;
}

bool LoadOrCreateSessionKey(std::string* outKeyHex, const std::wstring& exeDirOverride) {
    if (!outKeyHex) return false;
    bool lm = !IsPortableMode(exeDirOverride);
    std::wstring p = SessionKeyFilePath(exeDirOverride);
    std::string val;
    if (DpapiDecryptFromFile(p, &val, lm) && val.size() == 64) {
        *outKeyHex = val;
        return true;
    }
    std::string fresh = RandomHex(32);
    if (fresh.size() != 64) return false;
    if (!DpapiEncryptToFile(p, fresh, lm)) return false;
    *outKeyHex = fresh;
    return true;
}

bool MintLaunchToken(const std::string& hwidHash,
                     int64_t utcNow,
                     std::string* outToken,
                     const std::wstring& exeDirOverride) {
    if (!outToken || hwidHash.empty()) return false;
    std::string keyHex;
    if (!LoadOrCreateSessionKey(&keyHex, exeDirOverride)) return false;
    std::string nonce = RandomHex(16);
    if (nonce.empty()) return false;
    std::string payload = std::to_string(utcNow) + ":" + ToLowerHex(hwidHash) + ":" + nonce;
    std::string mac = HmacSha256Hex(keyHex, payload);
    if (mac.empty()) return false;
    *outToken = payload + ":" + mac;
    return true;
}

bool ConsumeLaunchToken(const std::string& token,
                        const std::string& expectedHwidHash,
                        int64_t utcNow,
                        const std::wstring& exeDirOverride) {
    if (token.empty() || expectedHwidHash.empty()) return false;
    size_t c1 = token.find(':');
    size_t c2 = (c1 == std::string::npos) ? c1 : token.find(':', c1 + 1);
    size_t c3 = (c2 == std::string::npos) ? c2 : token.find(':', c2 + 1);
    if (c1 == std::string::npos || c2 == std::string::npos || c3 == std::string::npos ||
        token.find(':', c3 + 1) != std::string::npos) return false;

    int64_t ts = 0;
    if (!ParseInt64(token.substr(0, c1), &ts)) return false;
    if (utcNow < ts - 10 || utcNow > ts + kLaunchTokenTtlSeconds) return false;

    std::string tokHwid = ToLowerHex(token.substr(c1 + 1, c2 - c1 - 1));
    std::string nonce = token.substr(c2 + 1, c3 - c2 - 1);
    std::string mac = ToLowerHex(token.substr(c3 + 1));
    if (nonce.size() < 16 || !ConstantTimeEquals(tokHwid, ToLowerHex(expectedHwidHash))) return false;

    std::string keyHex;
    bool lm = !IsPortableMode(exeDirOverride);
    if (!DpapiDecryptFromFile(SessionKeyFilePath(exeDirOverride), &keyHex, lm) || keyHex.size() != 64) return false;

    std::string payload = token.substr(0, c3);
    std::string expectedMac = HmacSha256Hex(keyHex, payload);
    if (!ConstantTimeEquals(mac, expectedMac)) return false;

    // One-time replay prevention: keep recent nonces inside used_nonces.txt.
    std::wstring np = UsedNoncesFilePath(exeDirOverride);
    std::vector<std::string> keep;
    {
        std::ifstream f(np);
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            size_t sp = line.find(' ');
            if (sp == std::string::npos) continue;
            int64_t nts = 0;
            if (!ParseInt64(line.substr(0, sp), &nts)) continue;
            if (utcNow - nts > kLaunchTokenTtlSeconds * 2) continue;
            std::string existing = line.substr(sp + 1);
            if (ConstantTimeEquals(existing, nonce)) return false;
            keep.push_back(line);
        }
    }
    keep.push_back(std::to_string(ts) + " " + nonce);
    std::string out;
    for (const auto& l : keep) out += l + "\n";
    return WriteAllBytes(np, out.data(), out.size());
}

bool WriteActiveSession(const std::string& hwidHash,
                        int64_t utcNow,
                        int64_t ttlSeconds,
                        bool isOverride,
                        const std::string& minVersion,
                        const std::wstring& exeDirOverride) {
    bool lm = !IsPortableMode(exeDirOverride);
    std::string plain = "{\"hwid\":\"" + json::Escape(ToLowerHex(hwidHash)) +
                        "\",\"issuedUtc\":" + std::to_string(utcNow) +
                        ",\"expiresUtc\":" + std::to_string(utcNow + ttlSeconds) +
                        ",\"override\":" + (isOverride ? "true" : "false") +
                        ",\"minVersion\":\"" + json::Escape(minVersion) + "\"}";
    return DpapiEncryptToFile(ActiveSessionFilePath(exeDirOverride), plain, lm);
}

bool ClearActiveSession(const std::wstring& exeDirOverride) {
    std::wstring p = ActiveSessionFilePath(exeDirOverride);
    if (!FileExistsLocal(p)) return true;
    return DeleteFileW(p.c_str()) != FALSE;
}

bool HasValidActiveSession(const std::string& expectedHwidHash,
                           int64_t utcNow,
                           const std::string& localVersion,
                           const std::wstring& exeDirOverride) {
    bool lm = !IsPortableMode(exeDirOverride);
    std::string plain;
    if (!DpapiDecryptFromFile(ActiveSessionFilePath(exeDirOverride), &plain, lm)) return false;
    std::map<std::string, std::string> f;
    if (!json::ParseFlat(plain, &f)) return false;
    std::string hwid = ToLowerHex(f["hwid"]);
    int64_t issued = 0;
    int64_t exp = 0;
    if (!ParseInt64(f["expiresUtc"], &exp)) return false;
    if (!ConstantTimeEquals(hwid, ToLowerHex(expectedHwidHash))) return false;
    if (ParseInt64(f["issuedUtc"], &issued) && issued > 0 && utcNow + 300 < issued) return false;
    if (utcNow > exp) return false;
    if (!f["minVersion"].empty() && !localVersion.empty() && f["override"] != "true" &&
        CompareSemver(localVersion, f["minVersion"]) < 0) {
        return false;
    }
    return true;
}

bool VerifyAuthenticodeSignature(const std::wstring& filePath) {
    if (!FileExistsLocal(filePath)) return false;
    WINTRUST_FILE_INFO fi{};
    fi.cbStruct = sizeof(fi);
    fi.pcwszFilePath = filePath.c_str();

    WINTRUST_DATA wd{};
    wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG status = WinVerifyTrust(nullptr, &action, &wd);
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &wd);
    return status == ERROR_SUCCESS;
}

bool IsDebuggerAttached() {
    if (IsDebuggerPresent()) return true;
    BOOL remote = FALSE;
    if (CheckRemoteDebuggerPresent(GetCurrentProcess(), &remote) && remote) return true;
    return false;
}

}  // namespace license_gate
}  // namespace cronq
