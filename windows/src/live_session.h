#pragma once
#include <string>

namespace cronq {
namespace live_session {

void Start();
void Pause();
void Stop();
void AskManual(const std::string& question);
void ClearHistory();
std::string Status();  // "idle", "listening", "paused"

}  // namespace live_session
}  // namespace cronq
