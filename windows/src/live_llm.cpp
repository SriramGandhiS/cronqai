#include "live_llm.h"
#include "common.h"
#include "jsonlite.h"
#include <winhttp.h>
#include <atomic>
#include <thread>

namespace cronq {
namespace live_llm {
namespace {

std::atomic<bool> g_cancel{false};
std::thread g_worker;

std::string ExtractSseText(const std::string& dataLine) {
    // Find "text": "..." inside Gemini SSE JSON payload
    const std::string needle = "\"text\": \"";
    size_t pos = dataLine.find(needle);
    if (pos == std::string::npos) {
        const std::string needle2 = "\"text\":\"";
        pos = dataLine.find(needle2);
        if (pos == std::string::npos) return {};
        pos += needle2.size();
    } else {
        pos += needle.size();
    }
    std::string out;
    while (pos < dataLine.size()) {
        char c = dataLine[pos++];
        if (c == '\\' && pos < dataLine.size()) {
            char next = dataLine[pos++];
            if (next == 'n') out.push_back('\n');
            else if (next == 't') out.push_back('\t');
            else if (next == '"' || next == '\\' || next == '/') out.push_back(next);
            else out.push_back(next);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string BuildPayload(const std::vector<std::pair<std::string, std::string>>& history,
                         const std::string& question) {
    std::string body =
        "{\"systemInstruction\":{\"parts\":[{\"text\":"
        "\"You are CRONQ Live, a rapid conversational assistant. "
        "Answer the question directly and concisely in 2-4 sentences or brief bullets. No filler.\"}]},"
        "\"contents\":[";

    bool first = true;
    for (const auto& turn : history) {
        if (!first) body += ",";
        first = false;
        body += "{\"role\":\"user\",\"parts\":[{\"text\":\"" + json::Escape(turn.first) + "\"}]},";
        body += "{\"role\":\"model\",\"parts\":[{\"text\":\"" + json::Escape(turn.second) + "\"}]}";
    }
    if (!first) body += ",";
    body += "{\"role\":\"user\",\"parts\":[{\"text\":\"" + json::Escape(question) + "\"}]}],";
    body += "\"generationConfig\":{\"temperature\":0.3,\"maxOutputTokens\":350}}";
    return body;
}

}  // namespace

void Cancel() {
    g_cancel.store(true);
    if (g_worker.joinable()) g_worker.join();
}

void StreamAnswer(const std::string& apiKey,
                  const std::string& model,
                  const std::vector<std::pair<std::string, std::string>>& history,
                  const std::string& question,
                  TokenCallback onToken,
                  DoneCallback onDone) {
    Cancel();
    g_cancel.store(false);

    g_worker = std::thread([apiKey, model, history, question, onToken, onDone]() {
        if (apiKey.empty()) {
            if (onDone) onDone("", "Gemini API key not configured in [Live] gemini_api_key.");
            return;
        }

        HINTERNET hSession = WinHttpOpen(L"CronqLive/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                         WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) {
            if (onDone) onDone("", "WinHttpOpen failed.");
            return;
        }
        HINTERNET hConnect = WinHttpConnect(hSession, L"generativelanguage.googleapis.com",
                                            INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hConnect) {
            WinHttpCloseHandle(hSession);
            if (onDone) onDone("", "WinHttpConnect failed.");
            return;
        }

        std::string path = "/v1beta/models/" + (model.empty() ? "gemini-2.5-flash-lite" : model) +
                           ":streamGenerateContent?alt=sse&key=" + apiKey;
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", Widen(path).c_str(), nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            if (onDone) onDone("", "WinHttpOpenRequest failed.");
            return;
        }

        std::string payload = BuildPayload(history, question);
        const wchar_t* headers = L"Content-Type: application/json\r\n";
        BOOL ok = WinHttpSendRequest(hRequest, headers, static_cast<DWORD>(-1L),
                                     const_cast<char*>(payload.data()),
                                     static_cast<DWORD>(payload.size()),
                                     static_cast<DWORD>(payload.size()), 0);
        if (ok) ok = WinHttpReceiveResponse(hRequest, nullptr);

        std::string fullReply;
        std::string errMsg;
        if (!ok) {
            errMsg = "Gemini streaming request failed (" + std::to_string(GetLastError()) + ").";
        } else {
            DWORD statusCode = 0;
            DWORD sz = sizeof(statusCode);
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                nullptr, &statusCode, &sz, nullptr);
            if (statusCode >= 400) {
                errMsg = "Gemini API returned HTTP " + std::to_string(statusCode);
            } else {
                std::string lineBuf;
                char chunk[4096];
                DWORD avail = 0;
                while (!g_cancel.load(std::memory_order_relaxed) &&
                       WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                    DWORD toRead = avail < sizeof(chunk) ? avail : sizeof(chunk);
                    DWORD read = 0;
                    if (!WinHttpReadData(hRequest, chunk, toRead, &read) || read == 0) break;
                    lineBuf.append(chunk, read);
                    size_t nl = 0;
                    while ((nl = lineBuf.find('\n')) != std::string::npos) {
                        std::string line = lineBuf.substr(0, nl);
                        lineBuf.erase(0, nl + 1);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        if (line.rfind("data: ", 0) == 0) {
                            std::string delta = ExtractSseText(line.substr(6));
                            if (!delta.empty()) {
                                fullReply += delta;
                                if (onToken) onToken(delta);
                            }
                        }
                    }
                }
            }
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        if (onDone && !g_cancel.load()) onDone(fullReply, errMsg);
    });
}

}  // namespace live_llm
}  // namespace cronq
