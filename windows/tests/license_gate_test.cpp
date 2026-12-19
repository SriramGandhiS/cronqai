#include <windows.h>

#include <cstdio>
#include <string>

#include "auth_gate.h"
#include "license_gate.h"

namespace lg = cronq::license_gate;

#define CHECK(x)                                        \
    do {                                                \
        if (!(x)) {                                     \
            std::printf("FAIL %d: %s\n", __LINE__, #x); \
            return 1;                                   \
        }                                               \
    } while (0)

int main() {
    // 1. Deterministic HWID (64-char lowercase SHA-256 hex).
    const std::string h1 = lg::ComputeHwidHash();
    const std::string h2 = lg::ComputeHwidHash();
    CHECK(h1.size() == 64 && h1 == h2);

    // 2. HTTP Date parser (RFC 7231 IMF-fixdate).
    int64_t parsedUtc = 0;
    CHECK(lg::ParseHttpDateUtc("Sat, 19 Dec 2026 09:05:12 GMT", &parsedUtc));
    CHECK(parsedUtc > 1700000000LL);
    CHECK(!lg::ParseHttpDateUtc("not-a-date", &parsedUtc));

    // 3. Manifest JSON parsing.
    const std::string keyNorm = "CRONQ-TEST-1234-ABCD";
    const std::string keyHash = lg::Sha256Hex(keyNorm);
    const std::string ovNorm = "UNIT-TEST-OVERRIDE-CODE";
    const std::string ovHash = lg::Sha256Hex(ovNorm);
    const std::string mJson =
        "{\n"
        "  \"latest_version\": \"1.1.0\",\n"
        "  \"min_version\": \"1.0.0\",\n"
        "  \"global_lock\": false,\n"
        "  \"lock_message\": \"Maintenance.\",\n"
        "  \"download_url\": \"https://example.com/cronq-win64.zip\",\n"
        "  \"sha256\": \"AABBCC\",\n"
        "  \"portable_download_url\": \"https://example.com/cronq-portable-win64.zip\",\n"
        "  \"portable_sha256\": \"DDEEFF\",\n"
        "  \"allowed_keys\": [\"" + keyHash + "\"],\n"
        "  \"revoked_hwids\": [\"deadbeef\"],\n"
        "  \"override_hashes\": [\"" + ovHash + "\"],\n"
        "  \"admin_hwids\": []\n"
        "}";
    lg::Manifest m;
    CHECK(lg::ParseManifestJson(mJson, &m));
    CHECK(m.latestVersion == "1.1.0" && m.minVersion == "1.0.0" && !m.globalLock);
    CHECK(m.sha256 == "aabbcc" && m.portableSha256 == "ddeeff");
    CHECK(lg::ContainsHash(m.allowedKeys, keyHash));
    CHECK(lg::ContainsHash(m.overrideHashes, ovHash));

    // 4. Master override works offline & under global_lock: true without saving license.dat.
    lg::Manifest locked = m;
    locked.globalLock = true;
    lg::LicenseRecord emptyRec{};
    bool shouldSave = true;
    lg::LicenseRecord outRec{};
    auto rOv = lg::EvaluateGate(locked, true, "1.0.0", h1, "  unit-test-override-code  ", parsedUtc, emptyRec, &shouldSave, &outRec);
    CHECK(rOv.allowed && rOv.usedOverride && !shouldSave);
    CHECK(cronq::auth_gate::UnlockWithOverride(ovNorm, m.overrideHashes));
    cronq::auth_gate::Lock();

    // 5. global_lock blocks non-override and includes admin email.
    auto rLock = lg::EvaluateGate(locked, true, "1.0.0", h1, keyNorm, parsedUtc, emptyRec);
    CHECK(!rLock.allowed && rLock.code == lg::GateCode::GlobalLock);
    CHECK(rLock.message.find("iamramm8@gmail.com") != std::string::npos);

    // 6. min_version blocks older client.
    lg::Manifest minV = m;
    minV.minVersion = "2.0.0";
    auto rMin = lg::EvaluateGate(minV, true, "1.0.0", h1, keyNorm, parsedUtc, emptyRec);
    CHECK(!rMin.allowed && rMin.code == lg::GateCode::MinVersion);

    // 7. Revoked HWID blocks.
    lg::Manifest rev = m;
    rev.revokedHwids.push_back(h1);
    auto rRev = lg::EvaluateGate(rev, true, "1.0.0", h1, keyNorm, parsedUtc, emptyRec);
    CHECK(!rRev.allowed && rRev.code == lg::GateCode::Revoked);

    // 8. Invalid key rejected with admin email.
    auto rBad = lg::EvaluateGate(m, true, "1.0.0", h1, "CRONQ-XXXX-XXXX-XXXX", parsedUtc, emptyRec);
    CHECK(!rBad.allowed && rBad.code == lg::GateCode::NeedKey);
    CHECK(rBad.message.find("iamramm8@gmail.com") != std::string::npos);

    // 9. Valid key activates 14-day lease and honors 24h offline grace.
    auto rAct = lg::EvaluateGate(m, true, "1.0.0", h1, "  cronq-test-1234-abcd ", parsedUtc, emptyRec, &shouldSave, &outRec);
    CHECK(rAct.allowed && shouldSave && outRec.expiresUtc == parsedUtc + lg::kTrialSeconds);
    auto rGrace = lg::EvaluateGate(m, false, "1.0.0", h1, "", parsedUtc + 3600, outRec);
    CHECK(rGrace.allowed && rGrace.usedOfflineGrace);
    auto rNoGrace = lg::EvaluateGate(m, false, "1.0.0", h1, "", parsedUtc + lg::kOfflineGraceSeconds + 60, outRec);
    CHECK(!rNoGrace.allowed && rNoGrace.code == lg::GateCode::NetworkError);
    auto rExp = lg::EvaluateGate(m, true, "1.0.0", h1, "", parsedUtc + lg::kTrialSeconds + 60, outRec);
    CHECK(!rExp.allowed && rExp.code == lg::GateCode::Expired);

    // 10. Portable DPAPI + 60s one-time HMAC-SHA256 launch token + replay rejection + .active_session.
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring pDir = std::wstring(tmp) + L"cronq_lg_test";
    CreateDirectoryW(pDir.c_str(), nullptr);
    std::wstring flag = pDir + L"\\portable.flag";
    CloseHandle(CreateFileW(flag.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    CHECK(lg::IsPortableMode(pDir));
    CHECK(lg::SaveLicense(outRec, pDir));
    lg::LicenseRecord loaded{};
    CHECK(lg::LoadLicense(&loaded, pDir) && loaded.keyHash == outRec.keyHash && loaded.expiresUtc == outRec.expiresUtc);

    std::string tok;
    const int64_t now = lg::UnixNowUtc();
    CHECK(lg::MintLaunchToken(h1, now, &tok, pDir));
    CHECK(lg::ConsumeLaunchToken(tok, h1, now, pDir));
    CHECK(!lg::ConsumeLaunchToken(tok, h1, now, pDir));  // replay rejected
    std::string expiredTok;
    CHECK(lg::MintLaunchToken(h1, now - 120, &expiredTok, pDir));
    CHECK(!lg::ConsumeLaunchToken(expiredTok, h1, now, pDir));  // >60s rejected

    CHECK(lg::WriteActiveSession(h1, now, 3600, false, "1.0.0", pDir));
    CHECK(lg::HasValidActiveSession(h1, now, "1.0.0", pDir));
    CHECK(!lg::HasValidActiveSession(h1, now, "0.9.0", pDir));
    CHECK(lg::ClearActiveSession(pDir));
    CHECK(!lg::HasValidActiveSession(h1, now, "1.0.0", pDir));

    // Clean temp fixture.
    DeleteFileW((pDir + L"\\data\\license.dat").c_str());
    DeleteFileW((pDir + L"\\data\\session.key").c_str());
    DeleteFileW((pDir + L"\\data\\used_nonces.txt").c_str());
    DeleteFileW((pDir + L"\\data\\.active_session").c_str());
    RemoveDirectoryW((pDir + L"\\data").c_str());
    DeleteFileW(flag.c_str());
    RemoveDirectoryW(pDir.c_str());

    std::puts("license_gate_test: all checks passed");
    return 0;
}
