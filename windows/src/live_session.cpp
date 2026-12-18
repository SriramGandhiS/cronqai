#include "live_session.h"
#include "common.h"
#include "config.h"
#include "jsonlite.h"
#include "live_audio.h"
#include "live_llm.h"
#include "live_stt.h"
#include "live_turn_logic.h"
#include "overlay.h"
#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace cronq {
namespace live_session {
namespace {

struct LiveConfig {
    std::string deepgramApiKey;
    std::string geminiApiKey;
    std::string groqApiKey;
    std::string liveModel = "gemini-2.5-flash-lite";
    bool liveAutoDetect = true;
};

LiveConfig LoadLiveConfig() {
    LiveConfig lc;
    std::wstring path = config::Path();
    wchar_t buf[1024]{};
    if (GetPrivateProfileStringW(L"Live", L"deepgram_api_key", L"", buf, 1024, path.c_str()) > 0)
        lc.deepgramApiKey = Narrow(buf);
    if (GetPrivateProfileStringW(L"Live", L"gemini_api_key", L"", buf, 1024, path.c_str()) > 0)
        lc.geminiApiKey = Narrow(buf);
    if (GetPrivateProfileStringW(L"Live", L"groq_api_key", L"", buf, 1024, path.c_str()) > 0)
        lc.groqApiKey = Narrow(buf);
    if (GetPrivateProfileStringW(L"Live", L"live_model", L"gemini-2.5-flash-lite", buf, 1024, path.c_str()) > 0)
        lc.liveModel = Narrow(buf);
    lc.liveAutoDetect = GetPrivateProfileIntW(L"Live", L"live_autodetect", 1, path.c_str()) != 0;
    return lc;
}

enum class State { Idle, Listening, Paused };
std::mutex g_mu;
State g_state = State::Idle;
live_logic::TurnCoordinator g_turnCoordinator(350);
live_logic::ProviderFailoverManager g_llmFailover({"gemini", "groq", "local_llama"});
std::vector<std::pair<std::string, std::string>> g_history;

void PostUiJson(const std::string& json) {
    HWND hwnd = overlay::Hwnd();
    if (!hwnd) return;
    auto* msg = new std::string(json);
    if (!PostMessageW(hwnd, WM_CRONQ_LOCALAI_DONE, 0, reinterpret_cast<LPARAM>(msg))) {
        delete msg;
    }
}

void PushState() {
    PostUiJson("{\"type\":\"live-state\",\"state\":\"" + Status() + "\"}");
}

bool LooksLikeQuestion(const std::string& s) {
    return s.size() >= 10;
}

void TriggerAnswer(const std::string& question) {
    if (question.empty()) return;
    const auto cfg = LoadLiveConfig();
    std::vector<std::pair<std::string, std::string>> histCopy;
    std::string activeProvider;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        histCopy = g_history;
        activeProvider = g_llmFailover.CurrentProvider(static_cast<int64_t>(GetTickCount64()));
        g_turnCoordinator.OnResponseStarted(g_turnCoordinator.ActiveTurnId());
    }

    PostUiJson("{\"type\":\"live-answer-start\",\"question\":\"" + json::Escape(question) +
               "\",\"provider\":\"" + json::Escape(activeProvider) + "\"}");

    live_llm::StreamAnswer(
        cfg.geminiApiKey, cfg.groqApiKey, cfg.liveModel, histCopy, question,
        [](const std::string& delta) {
            PostUiJson("{\"type\":\"live-answer-delta\",\"delta\":\"" + json::Escape(delta) + "\"}");
        },
        [question, activeProvider](const std::string& fullReply, const std::string& err) {
            if (!err.empty()) {
                std::string nextProvider;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    g_turnCoordinator.OnResponseFinished();
                    nextProvider = g_llmFailover.ReportFailure(
                        activeProvider, live_logic::ProviderError::NetworkError,
                        static_cast<int64_t>(GetTickCount64()));
                }
                PostUiJson("{\"type\":\"live-error\",\"error\":\"" + json::Escape(err) +
                           "\",\"nextProvider\":\"" + json::Escape(nextProvider) + "\"}");
            } else {
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    g_turnCoordinator.OnResponseFinished();
                    g_llmFailover.ReportSuccess(activeProvider);
                    g_history.emplace_back(question, fullReply);
                    if (g_history.size() > 6) g_history.erase(g_history.begin());
                }
                PostUiJson("{\"type\":\"live-answer-done\"}");
            }
        });
}

}  // namespace

std::string Status() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_state == State::Listening) return "listening";
    if (g_state == State::Paused) return "paused";
    return "idle";
}

void Start() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_state == State::Listening) return;
        g_state = State::Listening;
        g_turnCoordinator.Reset();
    }
    PushState();

    const auto cfg = LoadLiveConfig();
    bool sttOk = live_stt::Start(
        cfg.deepgramApiKey,
        [](const std::string& text, bool isFinal, bool speechFinal) {
            PostUiJson("{\"type\":\"live-transcript\",\"text\":\"" + json::Escape(text) +
                       "\",\"final\":" + (isFinal ? "true" : "false") + "}");
            if (isFinal) {
                std::string completed;
                bool cancelStale = false;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    auto action = g_turnCoordinator.OnTranscript(
                        text, isFinal, speechFinal, static_cast<int64_t>(GetTickCount64()));
                    if ((action == live_logic::TurnAction::CommitTurn ||
                         action == live_logic::TurnAction::CancelStaleAndCommit) &&
                        LoadLiveConfig().liveAutoDetect && LooksLikeQuestion(text)) {
                        completed = text;
                        cancelStale = (action == live_logic::TurnAction::CancelStaleAndCommit);
                    }
                }
                if (cancelStale) live_llm::Cancel();
                if (!completed.empty()) {
                    TriggerAnswer(completed);
                }
            }
        },
        [](const std::string& err) {
            PostUiJson("{\"type\":\"live-error\",\"error\":\"" + json::Escape(err) + "\"}");
            Stop();
        });

    if (!sttOk) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_state = State::Idle;
        PushState();
        return;
    }

    live_audio::Start([](const int16_t* pcm16, size_t samples) {
        live_stt::SendAudio(pcm16, samples);
    });
    Log("LIVE", "CRONQ Live session started.");
}

void Pause() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_state != State::Listening) return;
        g_state = State::Paused;
    }
    live_audio::Stop();
    live_stt::Stop();
    PushState();
    Log("LIVE", "CRONQ Live session paused.");
}

void Stop() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_state = State::Idle;
        g_turnCoordinator.Reset();
    }
    live_audio::Stop();
    live_stt::Stop();
    live_llm::Cancel();
    PushState();
    Log("LIVE", "CRONQ Live session stopped.");
}

void AskManual(const std::string& question) {
    TriggerAnswer(question);
}

void SaveKeys(const std::string& deepgramKey, const std::string& geminiKey) {
    std::wstring path = config::Path();
    if (!deepgramKey.empty())
        WritePrivateProfileStringW(L"Live", L"deepgram_api_key", Widen(deepgramKey).c_str(), path.c_str());
    if (!geminiKey.empty())
        WritePrivateProfileStringW(L"Live", L"gemini_api_key", Widen(geminiKey).c_str(), path.c_str());
    Log("LIVE", "Saved Live API keys to config.ini.");
}

void ClearHistory() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_history.clear();
    g_turnCoordinator.Reset();
}

}  // namespace live_session
}  // namespace cronq
