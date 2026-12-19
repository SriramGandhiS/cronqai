#include "auth_gate.h"

#include "license_gate.h"
#include <atomic>

namespace cronq {
namespace auth_gate {
namespace {

std::atomic<bool> g_unlocked{false};

}  // namespace

bool IsUnlocked() { return g_unlocked.load(std::memory_order_acquire); }

void Lock() { g_unlocked.store(false, std::memory_order_release); }

bool VerifyOverrideHash(const std::string& sha256Hex, const std::vector<std::string>& extraOverrideHashes) {
    if (license_gate::MatchesOverrideHash(sha256Hex, extraOverrideHashes)) {
        g_unlocked.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

bool UnlockWithOverride(const std::string& code, const std::vector<std::string>& extraOverrideHashes) {
    const std::string norm = license_gate::NormalizeInput(code);
    if (norm.empty()) return false;
    return VerifyOverrideHash(license_gate::Sha256Hex(norm), extraOverrideHashes);
}

}  // namespace auth_gate
}  // namespace cronq
