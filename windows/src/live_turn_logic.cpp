#include "live_turn_logic.h"
#include <algorithm>
#include <cctype>

namespace cronq {
namespace live_logic {
namespace {

std::string Trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

int64_t CooldownForError(ProviderError err) {
    switch (err) {
        case ProviderError::InvalidAuth:
        case ProviderError::QuotaExhausted:
            return 300000;  // 5 min
        case ProviderError::RateLimit:
            return 30000;   // 30 s
        case ProviderError::Timeout:
        case ProviderError::NetworkError:
        case ProviderError::ServerError:
            return 10000;   // 10 s
        case ProviderError::None:
        default:
            return 0;
    }
}

}  // namespace

TurnCoordinator::TurnCoordinator(int64_t debounceMs) : debounceMs_(debounceMs) {}

TurnAction TurnCoordinator::OnTranscript(const std::string& text, bool isFinal, bool speechFinal, int64_t nowMs) {
    std::string clean = Trim(text);
    if (clean.empty()) return TurnAction::Ignore;

    if (!isFinal) {
        state_.partial = clean;
        return TurnAction::UpdatePartial;
    }

    state_.partial.clear();
    if (!state_.pendingFinal.empty()) state_.pendingFinal += " ";
    state_.pendingFinal += clean;
    state_.lastFinalMs = nowMs;

    if (speechFinal) {
        if (state_.pendingFinal == state_.lastCommitted) {
            state_.pendingFinal.clear();
            return TurnAction::Ignore;
        }
        state_.lastCommitted = state_.pendingFinal;
        state_.pendingFinal.clear();
        ++state_.activeTurnId;
        return state_.responseInFlight ? TurnAction::CancelStaleAndCommit : TurnAction::CommitTurn;
    }
    return TurnAction::UpdatePartial;
}

TurnAction TurnCoordinator::OnTick(int64_t nowMs) {
    if (state_.pendingFinal.empty()) return TurnAction::Ignore;
    if (nowMs - state_.lastFinalMs < debounceMs_) return TurnAction::Ignore;
    if (state_.pendingFinal == state_.lastCommitted) {
        state_.pendingFinal.clear();
        return TurnAction::Ignore;
    }
    state_.lastCommitted = state_.pendingFinal;
    state_.pendingFinal.clear();
    ++state_.activeTurnId;
    return state_.responseInFlight ? TurnAction::CancelStaleAndCommit : TurnAction::CommitTurn;
}

void TurnCoordinator::OnResponseStarted(uint64_t turnId) {
    if (turnId == state_.activeTurnId) state_.responseInFlight = true;
}

void TurnCoordinator::OnResponseFinished() {
    state_.responseInFlight = false;
    state_.pendingFinal.clear();
}

void TurnCoordinator::Reset() {
    state_ = TurnState{};
}

ProviderFailoverManager::ProviderFailoverManager(std::vector<std::string> chain) {
    for (auto& name : chain) {
        ProviderHealth h;
        h.name = std::move(name);
        providers_.push_back(std::move(h));
    }
}

std::string ProviderFailoverManager::CurrentProvider(int64_t nowMs) const {
    if (providers_.empty()) return {};
    for (size_t offset = 0; offset < providers_.size(); ++offset) {
        const size_t idx = (currentIndex_ + offset) % providers_.size();
        const auto& p = providers_[idx];
        if (p.enabled && nowMs >= p.cooldownUntilMs) return p.name;
    }
    return providers_[currentIndex_].name;
}

void ProviderFailoverManager::ReportSuccess(const std::string& name) {
    for (size_t i = 0; i < providers_.size(); ++i) {
        if (providers_[i].name == name) {
            providers_[i].consecutiveFailures = 0;
            providers_[i].cooldownUntilMs = 0;
            providers_[i].lastError = ProviderError::None;
            currentIndex_ = i;
            return;
        }
    }
}

std::string ProviderFailoverManager::ReportFailure(const std::string& name, ProviderError err, int64_t nowMs) {
    for (size_t i = 0; i < providers_.size(); ++i) {
        if (providers_[i].name == name) {
            providers_[i].consecutiveFailures++;
            providers_[i].lastError = err;
            providers_[i].cooldownUntilMs = nowMs + CooldownForError(err);
            if (i == currentIndex_ && providers_.size() > 1) {
                currentIndex_ = (currentIndex_ + 1) % providers_.size();
            }
            break;
        }
    }
    return CurrentProvider(nowMs);
}

void ProviderFailoverManager::ResetCooldowns() {
    for (auto& p : providers_) {
        p.cooldownUntilMs = 0;
        p.consecutiveFailures = 0;
        p.lastError = ProviderError::None;
    }
    currentIndex_ = 0;
}

}  // namespace live_logic
}  // namespace cronq
