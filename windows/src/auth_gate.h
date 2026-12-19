#pragma once
#include <string>
#include <vector>

namespace cronq {
namespace auth_gate {

bool IsUnlocked();
void Lock();
// Verifies SHA-256 of normalized input against compiled MASTER_OVERRIDE_HASH or manifest override hashes.
bool UnlockWithOverride(const std::string& code, const std::vector<std::string>& extraOverrideHashes = {});
bool VerifyOverrideHash(const std::string& sha256Hex, const std::vector<std::string>& extraOverrideHashes = {});

}  // namespace auth_gate
}  // namespace cronq
