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

std::string ExtractJsonField(const std::string& dataLine, const char* key) {
    const std::string n1 = std::string("\"") + key + "\": \"";
    const std::string n2 = std::string("\"") + key + "\":\"";
    size_t pos = dataLine.find(n1);
    if (pos != std::string::npos) pos += n1.size();
    else {
        pos = dataLine.find(n2);
        if (pos == std::string::npos) return {};
        pos += n2.size();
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

std::string BuildGeminiPayload(const std::vector<std::pair<std::string, std::string>>& history,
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

std::string BuildGroqPayload(const std::vector<std::pair<std::string, std::string>>& history,
                             const std::string& question) {
    std::string body =
        "{\"model\":\"llama-3.1-8b-instant\",\"stream\":true,\"temperature\":0.3,\"max_tokens\":350,"
        "\"messages\":[{\"role\":\"system\",\"content\":"
        "\"You are CRONQ Live, a rapid conversational assistant. "
        "Answer the question directly and concisely in 2-4 sentences or brief bullets. No filler.\"}";
    for (const auto& turn : history) {
        body += ",{\"role\":\"user\",\"content\":\"" + json::Escape(turn.first) + "\"}";
        body += ",{\"role\":\"assistant\",\"content\":\"" + json::Escape(turn.second) + "\"}";
    }
    body += ",{\"role\":\"user\",\"content\":\"" + json::Escape(question) + "\"}]}";
    return body;
}

bool RunSseRequest(const wchar_t* host,
                   const std::wstring& path,
                   const std::wstring& extraHeaders,
                   const std::string& payload,
                   const char* tokenKey,
                   TokenCallback onToken,
                   std::string& fullReply,
                   std::string& errMsg) {
    HINTERNET hSession = WinHttpOpen(L"CronqLive/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { errMsg = "WinHttpOpen failed."; return false; }
    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); errMsg = "WinHttpConnect failed."; return false; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); errMsg = "WinHttpOpenRequest failed."; return false; }

    std::wstring headers = L"Content-Type: application/json\r\n" + extraHeaders;
    BOOL ok = WinHttpSendRequest(hRequest, headers.c_str(), static_cast<DWORD>(-1L),
                                 const_cast<char*>(payload.data()),
                                 static_cast<DWORD>(payload.size()),
                                 static_cast<DWORD>(payload.size()), 0);
    if (ok) ok = WinHttpReceiveResponse(hRequest, nullptr);

    bool success = false;
    if (!ok) {
        errMsg = "HTTPS request failed (" + std::to_string(GetLastError()) + ").";
    } else {
        DWORD statusCode = 0;
        DWORD sz = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            nullptr, &statusCode, &sz, nullptr);
        if (statusCode >= 400) {
            errMsg = "API returned HTTP " + std::to_string(statusCode);
        } else {
            success = true;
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
                        std::string data = line.substr(6);
                        if (data == "[DONE]") continue;
                        std::string delta = ExtractJsonField(data, tokenKey);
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
    return success;
}

}  // namespace

void Cancel() {
    g_cancel.store(true);
    if (g_worker.joinable()) g_worker.join();
}

void StreamAnswer(const std::string& apiKey,
                  const std::string& groqApiKey,
                  const std::string& model,
                  const std::vector<std::pair<std::string, std::string>>& history,
                  const std::string& question,
                  TokenCallback onToken,
                  DoneCallback onDone) {
    Cancel();
    g_cancel.store(false);

    g_worker = std::thread([apiKey, groqApiKey, model, history, question, onToken, onDone]() {
        std::string fullReply;
        std::string errMsg;
        bool ok = false;

        if (!apiKey.empty()) {
            std::string path = "/v1beta/models/" + (model.empty() ? "gemini-2.5-flash-lite" : model) +
                               ":streamGenerateContent?alt=sse&key=" + apiKey;
            ok = RunSseRequest(L"generativelanguage.googleapis.com", Widen(path), L"",
                               BuildGeminiPayload(history, question), "text", onToken, fullReply, errMsg);
        }

        if (!ok && !g_cancel.load() && !groqApiKey.empty()) {
            Log("LIVE_LLM", "Gemini failed (%s); failing over to Groq.", errMsg.c_str());
            fullReply.clear();
            errMsg.clear();
            std::wstring auth = L"Authorization: Bearer " + Widen(groqApiKey) + L"\r\n";
            ok = RunSseRequest(L"api.groq.com", L"/openai/v1/chat/completions", auth,
                               BuildGroqPayload(history, question), "content", onToken, fullReply, errMsg);
        }

        if (!ok && !g_cancel.load()) {
            Log("LIVE_LLM", "Failing over to Local AI (127.0.0.1:9931).");
            fullReply.clear();
            errMsg.clear();
            HINTERNET hSes = WinHttpOpen(L"CronqLive/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                         WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!hSes) {
                LogErr("LIVE_LLM", "Local AI WinHttpOpen failed (%lu)", GetLastError());
            } else {
                HINTERNET hCon = WinHttpConnect(hSes, L"127.0.0.1", 9931, 0);
                if (!hCon) {
                    LogErr("LIVE_LLM", "Local AI WinHttpConnect failed (%lu)", GetLastError());
                } else {
                    HINTERNET hReq = WinHttpOpenRequest(hCon, L"POST", L"/v1/chat/completions", nullptr,
                                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
                    if (!hReq) {
                        LogErr("LIVE_LLM", "Local AI WinHttpOpenRequest failed (%lu)", GetLastError());
                    } else {
                        std::string payload = BuildGroqPayload(history, question);
                        const wchar_t* hdr = L"Content-Type: application/json\r\n";
                        if (WinHttpSendRequest(hReq, hdr, static_cast<DWORD>(-1L),
                                               const_cast<char*>(payload.data()),
                                               static_cast<DWORD>(payload.size()),
                                               static_cast<DWORD>(payload.size()), 0) &&
                            WinHttpReceiveResponse(hReq, nullptr)) {
                            ok = true;
                            std::string lineBuf;
                            char chunk[4096];
                            DWORD avail = 0;
                            while (!g_cancel.load(std::memory_order_relaxed) &&
                                   WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                                DWORD toRead = avail < sizeof(chunk) ? avail : sizeof(chunk);
                                DWORD read = 0;
                                if (!WinHttpReadData(hReq, chunk, toRead, &read) || read == 0) break;
                                lineBuf.append(chunk, read);
                                size_t nl = 0;
                                while ((nl = lineBuf.find('\n')) != std::string::npos) {
                                    std::string line = lineBuf.substr(0, nl);
                                    lineBuf.erase(0, nl + 1);
                                    if (!line.empty() && line.back() == '\r') line.pop_back();
                                    if (line.rfind("data: ", 0) == 0) {
                                        std::string data = line.substr(6);
                                        if (data == "[DONE]") continue;
                                        std::string delta = ExtractJsonField(data, "content");
                                        if (!delta.empty()) {
                                            fullReply += delta;
                                            if (onToken) onToken(delta);
                                        }
                                    }
                                }
                            }
                        }
                        WinHttpCloseHandle(hReq);
                    }
                    WinHttpCloseHandle(hCon);
                }
                WinHttpCloseHandle(hSes);
            }
        }

        if (ok) errMsg.clear();
        if (!ok && errMsg.empty()) errMsg = "Local AI (127.0.0.1:9931) unreachable (err=" + std::to_string(GetLastError()) + ").";
        if (onDone && !g_cancel.load()) onDone(fullReply, errMsg);
    });
}

}  // namespace live_llm
}  // namespace cronq
