#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace cronq {
namespace live_logic {

enum class TurnAction {
    Ignore,
    UpdatePartial,
    CommitTurn,
    CancelStaleAndCommit
};

struct TurnState {
    std::string partial;
    std::string pendingFinal;
    std::string lastCommitted;
    int64_t lastFinalMs = 0;
    bool responseInFlight = false;
    uint64_t activeTurnId = 0;
};

class TurnCoordinator {
public:
    explicit TurnCoordinator(int64_t debounceMs = 350);

    TurnAction OnTranscript(const std::string& text, bool isFinal, bool speechFinal, int64_t nowMs);
    TurnAction OnTick(int64_t nowMs);
    void OnResponseStarted(uint64_t turnId);
    void OnResponseFinished();
    void Reset();

    const std::string& PendingText() const { return state_.pendingFinal; }
    const std::string& PartialText() const { return state_.partial; }
    uint64_t ActiveTurnId() const { return state_.activeTurnId; }

private:
    int64_t debounceMs_;
    TurnState state_;
};

enum class ProviderError {
    None,
    RateLimit,
    QuotaExhausted,
    InvalidAuth,
    Timeout,
    NetworkError,
    ServerError
};

struct ProviderHealth {
    std::string name;
    bool enabled = true;
    int64_t cooldownUntilMs = 0;
    int consecutiveFailures = 0;
    ProviderError lastError = ProviderError::None;
};

class ProviderFailoverManager {
public:
    explicit ProviderFailoverManager(std::vector<std::string> chain);

    std::string CurrentProvider(int64_t nowMs) const;
    void ReportSuccess(const std::string& name);
    std::string ReportFailure(const std::string& name, ProviderError err, int64_t nowMs);
    void ResetCooldowns();
    const std::vector<ProviderHealth>& Providers() const { return providers_; }

private:
    std::vector<ProviderHealth> providers_;
    size_t currentIndex_ = 0;
};

}  // namespace live_logic
}  // namespace cronq
