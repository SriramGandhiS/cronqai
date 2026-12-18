#include "live_stt.h"
#include "common.h"
#include "jsonlite.h"
#include <winhttp.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace cronq {
namespace live_stt {
namespace {

std::atomic<bool> g_running{false};
std::atomic<bool> g_connected{false};
std::mutex g_wsMutex;
HINTERNET g_session = nullptr;
HINTERNET g_connect = nullptr;
HINTERNET g_request = nullptr;
HINTERNET g_ws = nullptr;
std::thread g_recvThread;
TranscriptCallback g_onTranscript;
ErrorCallback g_onError;

std::string ExtractJsonStringField(const std::string& json, const char* key) {
    std::string needle = std::string("\"") + key + "\":\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos += needle.size();
    std::string out;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            char next = json[pos++];
            if (next == '"' || next == '\\' || next == '/') out.push_back(next);
            else if (next == 'n') out.push_back('\n');
            else if (next == 't') out.push_back('\t');
            else out.push_back(next);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool ExtractJsonBoolField(const std::string& json, const char* key) {
    std::string needle = std::string("\"") + key + "\":true";
    return json.find(needle) != std::string::npos;
}

void RecvLoop() {
    std::vector<char> buf(16384);
    std::string accum;
    while (g_running.load(std::memory_order_relaxed)) {
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType{};
        HINTERNET ws = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_wsMutex);
            ws = g_ws;
        }
        if (!ws) break;

        DWORD err = WinHttpWebSocketReceive(ws, buf.data(), static_cast<DWORD>(buf.size()), &bytesRead, &bufType);
        if (err != NO_ERROR) {
            if (g_running.load() && g_onError) {
                g_onError("Deepgram WebSocket receive error (" + std::to_string(err) + ")");
            }
            break;
        }
        if (bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            break;
        }
        if (bytesRead > 0) {
            accum.append(buf.data(), bytesRead);
        }
        if (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
            std::string transcript = ExtractJsonStringField(accum, "transcript");
            bool isFinal = ExtractJsonBoolField(accum, "is_final");
            bool speechFinal = ExtractJsonBoolField(accum, "speech_final");
            if (!transcript.empty() && g_onTranscript) {
                g_onTranscript(transcript, isFinal, speechFinal);
            }
            accum.clear();
        }
    }
    g_connected.store(false);
}

}  // namespace

bool Start(const std::string& apiKey, TranscriptCallback onTranscript, ErrorCallback onError) {
    Stop();
    if (apiKey.empty()) {
        if (onError) onError("Deepgram API key not configured in [Live] deepgram_api_key.");
        return false;
    }

    g_onTranscript = std::move(onTranscript);
    g_onError = std::move(onError);

    g_session = WinHttpOpen(L"CronqLive/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!g_session) return false;

    g_connect = WinHttpConnect(g_session, L"api.deepgram.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!g_connect) { Stop(); return false; }

    const wchar_t* path =
        L"/v1/listen?encoding=linear16&sample_rate=16000&channels=1&model=nova-2"
        L"&interim_results=true&punctuate=true&endpointing=300&utterance_end_ms=1000";
    g_request = WinHttpOpenRequest(g_connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!g_request) { Stop(); return false; }

    if (!WinHttpSetOption(g_request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
        Stop();
        return false;
    }

    std::wstring authHeader = L"Authorization: Token " + Widen(apiKey);
    if (!WinHttpAddRequestHeaders(g_request, authHeader.c_str(), static_cast<DWORD>(-1L),
                                  WINHTTP_ADDREQ_FLAG_ADD)) {
        Stop();
        return false;
    }

    if (!WinHttpSendRequest(g_request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(g_request, nullptr)) {
        if (g_onError) g_onError("Failed to connect to Deepgram streaming API.");
        Stop();
        return false;
    }

    g_ws = WinHttpWebSocketCompleteUpgrade(g_request, 0);
    WinHttpCloseHandle(g_request);
    g_request = nullptr;
    if (!g_ws) {
        if (g_onError) g_onError("Deepgram WebSocket upgrade failed.");
        Stop();
        return false;
    }

    g_running.store(true);
    g_connected.store(true);
    g_recvThread = std::thread(RecvLoop);
    Log("LIVE_STT", "Deepgram WebSocket connected.");
    return true;
}

void SendAudio(const int16_t* pcm16, size_t samples) {
    if (!g_connected.load(std::memory_order_relaxed) || !pcm16 || samples == 0) return;
    std::lock_guard<std::mutex> lk(g_wsMutex);
    if (!g_ws) return;
    WinHttpWebSocketSend(g_ws, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                         const_cast<int16_t*>(pcm16), static_cast<DWORD>(samples * sizeof(int16_t)));
}

void Stop() {
    g_running.store(false);
    g_connected.store(false);
    {
        std::lock_guard<std::mutex> lk(g_wsMutex);
        if (g_ws) {
            WinHttpWebSocketClose(g_ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(g_ws);
            g_ws = nullptr;
        }
    }
    if (g_recvThread.joinable()) g_recvThread.join();
    if (g_request) { WinHttpCloseHandle(g_request); g_request = nullptr; }
    if (g_connect) { WinHttpCloseHandle(g_connect); g_connect = nullptr; }
    if (g_session) { WinHttpCloseHandle(g_session); g_session = nullptr; }
    g_onTranscript = nullptr;
    g_onError = nullptr;
}

bool IsConnected() { return g_connected.load(); }

}  // namespace live_stt
}  // namespace cronq
