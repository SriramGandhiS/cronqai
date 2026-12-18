#include "live_turn_logic.h"
#include <cassert>
#include <cstdio>

using namespace cronq::live_logic;

static void TestTurnCoordinator() {
    TurnCoordinator tc(350);

    // Partial transcript does not commit
    assert(tc.OnTranscript("what is", false, false, 1000) == TurnAction::UpdatePartial);
    assert(tc.PartialText() == "what is");

    // Final without speechFinal waits for debounce
    assert(tc.OnTranscript("what is RAII", true, false, 1100) == TurnAction::UpdatePartial);
    assert(tc.OnTick(1300) == TurnAction::Ignore);
    assert(tc.OnTick(1460) == TurnAction::CommitTurn);
    assert(tc.ActiveTurnId() == 1);

    // Duplicate commit is ignored
    assert(tc.OnTranscript("what is RAII", true, true, 1500) == TurnAction::Ignore);

    // New turn while response in flight cancels stale
    tc.OnResponseStarted(1);
    assert(tc.OnTranscript("explain move semantics", true, true, 1600) == TurnAction::CancelStaleAndCommit);
    assert(tc.ActiveTurnId() == 2);
    tc.OnResponseFinished();
}

static void TestFailoverManager() {
    ProviderFailoverManager mgr({"gemini", "groq", "local_llama"});
    assert(mgr.CurrentProvider(1000) == "gemini");

    // Rate limit puts gemini in 30s cooldown and fails over to groq
    std::string next = mgr.ReportFailure("gemini", ProviderError::RateLimit, 1000);
    assert(next == "groq");
    assert(mgr.CurrentProvider(15000) == "groq");

    // After cooldown expires, gemini is eligible again if groq fails
    next = mgr.ReportFailure("groq", ProviderError::Timeout, 35000);
    assert(next == "local_llama" || next == "gemini");

    mgr.ResetCooldowns();
    assert(mgr.CurrentProvider(36000) == "gemini");
}

int main() {
    TestTurnCoordinator();
    TestFailoverManager();
    std::printf("live_logic_test: all assertions passed\n");
    return 0;
}
