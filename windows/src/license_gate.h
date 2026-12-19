#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cronq {
namespace license_gate {

constexpr char kAdminContact[] = "iamramm8@gmail.com";
constexpr int64_t kTrialSeconds = 14LL * 24LL * 3600LL;
constexpr int64_t kOfflineGraceSeconds = 24LL * 3600LL;
constexpr int64_t kLaunchTokenTtlSeconds = 60LL;
constexpr int64_t kActiveSessionTtlSeconds = 24LL * 3600LL;

struct Manifest {
    bool parsed = false;
    std::string latestVersion;
    std::string minVersion;
    bool globalLock = false;
    std::string lockMessage;
    std::string downloadUrl;
    std::string sha256;
    std::string portableDownloadUrl;
    std::string portableSha256;
    std::vector<std::string> allowedKeys;
    std::vector<std::string> revokedHwids;
    std::vector<std::string> overrideHashes;
    std::vector<std::string> adminHwids;
};

struct LicenseRecord {
    bool valid = false;
    std::string hwidHash;
    std::string keyHash;
    int64_t firstUtc = 0;
    int64_t lastUtc = 0;
    int64_t expiresUtc = 0;
    bool isOverride = false;
};

enum class GateCode {
    Allowed,
    NeedKey,
    Expired,
    Revoked,
    GlobalLock,
    MinVersion,
    NetworkError,
    ClockError,
};

struct GateResult {
    GateCode code = GateCode::NeedKey;
    bool allowed = false;
    bool usedOverride = false;
    bool usedOfflineGrace = false;
    bool isAdminHwid = false;
    int64_t expiresUtc = 0;
    std::string message;
};

// Runtime mode and directories (Portable mode activates when portable.flag sits next to the exe).
std::wstring SelfExePath();
std::wstring SelfDir();
bool IsPortableMode(const std::wstring& exeDirOverride = L"");
std::wstring PortableDataDir(const std::wstring& exeDirOverride = L"");
std::wstring LicenseDir(const std::wstring& exeDirOverride = L"");
std::wstring LicenseFilePath(const std::wstring& exeDirOverride = L"");
std::wstring SessionKeyFilePath(const std::wstring& exeDirOverride = L"");
std::wstring ActiveSessionFilePath(const std::wstring& exeDirOverride = L"");
std::wstring UsedNoncesFilePath(const std::wstring& exeDirOverride = L"");

// Normalization, comparison, hashing, and HTTP date helpers.
std::string NormalizeInput(const std::string& raw);
std::string ToLowerHex(const std::string& raw);
bool ConstantTimeEquals(const std::string& a, const std::string& b);
int CompareSemver(const std::string& a, const std::string& b);
int64_t UnixNowUtc();
bool ParseHttpDateUtc(const std::string& httpDate, int64_t* outUnixUtc);

std::string Sha256BytesHex(const void* data, size_t size);
std::string Sha256Hex(const std::string& text);
std::string Sha256FileHex(const std::wstring& path);
std::string HmacSha256Hex(const std::string& key, const std::string& data);
std::string RandomHex(size_t numBytes);

// Stable Windows HWID (SHA-256 of MachineGuid | SMBIOS UUID | primary disk serial; no MAC addresses).
std::string ComputeHwidHash();

// Manifest JSON parsing.
bool ParseManifestJson(const std::string& body, Manifest* out);
bool ContainsHash(const std::vector<std::string>& list, const std::string& candidate);
bool MatchesOverrideHash(const std::string& sha256Hex, const std::vector<std::string>& extraOverrideHashes);
std::string EnsureContactSuffix(const std::string& msg);

// DPAPI storage (CRYPTPROTECT_LOCAL_MACHINE in Full Install; CurrentUser in Portable Mode).
bool DpapiEncryptToFile(const std::wstring& path, const std::string& plaintext, bool localMachine);
bool DpapiDecryptFromFile(const std::wstring& path, std::string* outPlaintext, bool localMachine);
bool LoadLicense(LicenseRecord* out, const std::wstring& exeDirOverride = L"");
bool SaveLicense(const LicenseRecord& rec, const std::wstring& exeDirOverride = L"");

// Zero-API gate evaluation. Override is evaluated first and never mutates license.dat or config.ini.
GateResult EvaluateGate(const Manifest& manifest,
                        bool manifestFetched,
                        const std::string& localVersion,
                        const std::string& hwidHash,
                        const std::string& userInputKeyOrOverride,
                        int64_t utcNow,
                        const LicenseRecord& storedLicense,
                        bool* outShouldSaveLicense = nullptr,
                        LicenseRecord* outNewLicense = nullptr);

// 60-second one-time HMAC-SHA256 launch token + .active_session lease for CronqSvc.
bool LoadOrCreateSessionKey(std::string* outKeyHex, const std::wstring& exeDirOverride = L"");
bool MintLaunchToken(const std::string& hwidHash,
                     int64_t utcNow,
                     std::string* outToken,
                     const std::wstring& exeDirOverride = L"");
bool ConsumeLaunchToken(const std::string& token,
                        const std::string& expectedHwidHash,
                        int64_t utcNow,
                        const std::wstring& exeDirOverride = L"");

bool WriteActiveSession(const std::string& hwidHash,
                        int64_t utcNow,
                        int64_t ttlSeconds,
                        bool isOverride,
                        const std::string& minVersion,
                        const std::wstring& exeDirOverride = L"");
bool ClearActiveSession(const std::wstring& exeDirOverride = L"");
bool HasValidActiveSession(const std::string& expectedHwidHash,
                           int64_t utcNow,
                           const std::string& localVersion = "",
                           const std::wstring& exeDirOverride = L"");

// Runtime integrity checks (Authenticode signature via WinVerifyTrust + debugger probe).
bool VerifyAuthenticodeSignature(const std::wstring& filePath);
bool IsDebuggerAttached();

}  // namespace license_gate
}  // namespace cronq
