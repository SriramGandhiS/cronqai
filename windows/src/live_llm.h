#pragma once
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace cronq {
namespace live_llm {

using TokenCallback = std::function<void(const std::string& tokenDelta)>;
using DoneCallback = std::function<void(const std::string& fullReply, const std::string& error)>;

void StreamAnswer(const std::string& apiKey,
                  const std::string& groqApiKey,
                  const std::string& model,
                  const std::vector<std::pair<std::string, std::string>>& history,
                  const std::string& question,
                  TokenCallback onToken,
                  DoneCallback onDone);
void Cancel();

}  // namespace live_llm
}  // namespace cronq
