#pragma once
#include <string>

namespace cronq {
namespace auth_gate {

bool IsUnlocked();
void Lock();
bool UnlockOwner(const std::string& user, const std::string& pass);
bool VerifyTokenWithServer(const std::string& token, const std::string& version);

}  // namespace auth_gate
}  // namespace cronq
