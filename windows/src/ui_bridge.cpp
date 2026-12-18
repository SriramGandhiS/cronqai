#include <windows.h>
#include <winhttp.h>
#include <thread>
#pragma comment(lib, "winhttp.lib")
#include "ui_bridge.h"
#include "live_session.h"

#include <deque>
#include <locale>
#include <sstream>
#include <utility>

#include "browser.h"
#include "app.h"
#include "ghost.h"
#include "input.h"
#include "jsonlite.h"
#include "overlay.h"
#include "snap.h"
#include "theme.h"
namespace cronq {
namespace ui {
namespace {
bool g_ready = false;
std::deque<std::string> g_queue;
bool Number(const std::map<std::string, std::string>& m, const char* key, int* value) {
    auto it = m.find(key);
    return it != m.end() && json::ParseInt(it->second, 0, 100000, value);
}
}  // namespace
bool IsReady() { return g_ready; }
void Reset() {
    g_ready = false;
    g_queue.clear();
}
void PostToUi(const std::string& msg) {
    if (!browser::IsAvailable()) return;
    if (g_ready)
        browser::PostUiMessage(msg);
    else {
        // DECISION: bounded pre-ready queue; state itself is recomputed on ready.
        if (g_queue.size() == 32) g_queue.pop_front();
        g_queue.push_back(msg);
    }
}
void PushState() {
    if (!browser::IsAvailable()) return;
    int x, y, w, h;
    overlay::GetGeometry(&x, &y, &w, &h);
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << "{\"type\":\"state\",\"mode\":\""
      << (input::GetKeyMode() == KeyMode::Exclusive ? "exclusive" : "mirror")
      << "\",\"ghost\":" << (input::GetGhostMode() == input::GhostMode::On ? "true" : "false")
      << ",\"grab\":\""
      << (input::GetGrabStatus() == input::GrabStatus::Failed   ? "failed"
          : input::GetGrabStatus() == input::GrabStatus::Active ? "active"
                                                                : "none")
      << "\",\"app\":\"" << json::Escape(overlay::CurrentApp()) << "\",\"opacity\":" << overlay::GetOpacity()
      << ",\"width\":" << w << ",\"height\":" << h
      << ",\"appearance\":" << theme::Mode() << ",\"palette\":" << theme::PaletteJson()
      << ",\"canBack\":" << (browser::CanGoBack() ? "true" : "false")
      << ",\"loading\":" << (browser::IsLoading() ? "true" : "false")
      << ",\"progress\":" << browser::Progress() << ",\"url\":\"" << json::Escape(browser::CurrentUri())
      << "\",\"popup\":" << (browser::HasPopup() ? "true" : "false") << ",\"scale\":" << overlay::Scale()
      << "}";
    const auto state = s.str();
    if (!g_ready) return;
    PostToUi(state);
}
void OnMessage(const std::string& text) {
    std::map<std::string, std::string> m;
    if (!json::ParseFlat(text, &m)) {
        LogErr("UI", "Rejected malformed message");
        return;
    }
    const auto& type = m["type"];
    if (type == "ready") {
        g_ready = true;
        auto queued = std::move(g_queue);
        g_queue.clear();
        for (const auto& msg : queued) PostToUi(msg);
        PushState();
        const auto timing = ghost::GetTiming();
        PostToUi("{\"type\":\"ghost-settings\",\"engine\":" + std::to_string(static_cast<int>(timing.engine)) + ",\"human\":" + std::string(timing.human ? "true" : "false") +
                 ",\"safe\":" + (timing.safe ? "true" : "false") +
                 ",\"speed\":" + std::to_string(timing.speed) + "}");
        app::SetTestEntryText(app::TestEntryText(), true);
        return;
    }
    if (!g_ready) return;
    if (type == "appearance") {
        int mode;
        if (Number(m,"mode",&mode) && mode <= 3) {
            if (!theme::SetMode(mode)) overlay::ShowToast("Could not save appearance");
            PushState();
        }
    } else if (type == "slot") {
        // Ignore a late rectangle from the page that was just switched away from.
        if (m["app"] != overlay::CurrentApp() || (m["popup"] == "true") != browser::HasPopup()) return;
        int x, y, w, h;
        if (!Number(m, "x", &x) || !Number(m, "y", &y) || !Number(m, "w", &w) || !Number(m, "h", &h)) return;
        RECT r = {x, y, x + w, y + h};
        browser::ResizeContent(r);
        } else if (type == "localai-query") {
        auto it = m.find("prompt");
        if (it != m.end()) {
            std::string prompt = it->second;
            std::thread([prompt]() {
                HINTERNET hSession = WinHttpOpen(L"CronqLocalAI/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
                if (!hSession) return;
                HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", 9931, 0);
                if (!hConnect) { WinHttpCloseHandle(hSession); return; }
                HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/v1/chat/completions", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
                if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return; }

                // Escape prompt for JSON
                std::string escaped;
                for (char c : prompt) {
                    if (c == '"') escaped += "\\\"";
                    else if (c == '\\') escaped += "\\\\";
                    else if (c == '\n') escaped += "\\n";
                    else if (c == '\r') escaped += "\\r";
                    else if (c == '\t') escaped += "\\t";
                    else escaped += c;
                }
                std::string sysPrompt = "You are an intelligent, ultra-fast AI assistant. Give concise, razor-sharp, direct answers without unnecessary filler or preamble.";
                std::string body = "{\"messages\":[{\"role\":\"system\",\"content\":\"" + sysPrompt + "\"},{\"role\":\"user\",\"content\":\"" + escaped + "\"}],\"max_tokens\":256,\"temperature\":0.6}";
                LPCWSTR headers = L"Content-Type: application/json\r\n";
                BOOL bResults = WinHttpSendRequest(hRequest, headers, (DWORD)-1, (LPVOID)body.c_str(), (DWORD)body.length(), (DWORD)body.length(), 0);
                if (bResults) bResults = WinHttpReceiveResponse(hRequest, nullptr);

                std::string responseText;
                if (bResults) {
                    DWORD dwSize = 0;
                    do {
                        DWORD dwDownloaded = 0;
                        if (!WinHttpQueryDataAvailable(hRequest, &dwSize)) break;
                        if (dwSize == 0) break;
                        std::vector<char> buf(dwSize + 1);
                        if (!WinHttpReadData(hRequest, buf.data(), dwSize, &dwDownloaded)) break;
                        buf[dwDownloaded] = 0;
                        responseText.append(buf.data(), dwDownloaded);
                    } while (dwSize > 0);
                }
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);

                // Parse content from OpenAI json format: "content":"..."
                std::string content = "Offline AI error: no response";
                size_t cpos = responseText.find("\"content\":\"");
                if (cpos != std::string::npos) {
                    cpos += 11;
                    size_t endpos = cpos;
                    while (endpos < responseText.length()) {
                        if (responseText[endpos] == '"' && responseText[endpos - 1] != '\\') break;
                        endpos++;
                    }
                    content = responseText.substr(cpos, endpos - cpos);
                } else if (!responseText.empty()) {
                    content = responseText;
                }

                // Post reply back to WebView2 UI
                // Escape for sending in jsonlite
                std::string safeContent;
                for (char c : content) {
                    if (c == '"') safeContent += "\\\"";
                    else if (c == '\\') safeContent += "\\\\";
                    else if (c == '\n') safeContent += "\\n";
                    else if (c == '\r') safeContent += "\\r";
                    else if (c == '\t') safeContent += "\\t";
                    else safeContent += c;
                }
                std::string* pMsg = new std::string("{\"type\":\"localai-reply\",\"text\":\"" + safeContent + "\"}");
                if (overlay::Hwnd()) {
                    PostMessageW(overlay::Hwnd(), WM_CRONQ_LOCALAI_DONE, 0, reinterpret_cast<LPARAM>(pMsg));
                } else {
                    delete pMsg;
                }
            }).detach();
        }
} else if (type == "nav") {
        const auto& app = m["app"];
        if (app == "home" || app == "browser" || app == "chatgpt" || app == "claude" || app == "gemini" || app == "localai" || app == "live" || app == "ghost") overlay::SwitchApp(app);
    } else if (type == "back")
        overlay::Back();
    else if (type == "live-start")
        live_session::Start();
    else if (type == "live-pause")
        live_session::Pause();
    else if (type == "live-stop")
        live_session::Stop();
    else if (type == "live-clear")
        live_session::ClearHistory();
    else if (type == "live-ask")
        live_session::AskManual(m["text"]);
    else if (type == "live-save-keys")
        live_session::SaveKeys(m["deepgram"], m["gemini"]);
    else if (type == "launch-cicada") {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
        ShellExecuteW(nullptr, L"open", (dir + L"\\cicada\\Cicada.exe").c_str(), nullptr,
                      (dir + L"\\cicada").c_str(), SW_SHOWNORMAL);
    } else if (type == "launch-cicadalive") {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
        ShellExecuteW(nullptr, L"open", (dir + L"\\cicadalive\\CicadaLive.exe").c_str(), nullptr,
                      (dir + L"\\cicadalive").c_str(), SW_SHOWNORMAL);
    }
    else if (type == "reset")
        overlay::UniversalReset();
    else if (type == "snap")
        snap::Run();
    else if (type == "ghost-start")
        ghost::OnGhostStartRequested();
    else if (type == "ghost-text") {
        auto it = m.find("value");
        if (it != m.end()) {
            ghost::OnGhostText(it->second);
        }
    } else if (type == "ghost-settings") {
        bool human = (m.find("human") != m.end() && m.at("human") == "true");
        int speed = 0;
        Number(m, "speed", &speed);
        bool safe = (m.find("safe") != m.end() && m.at("safe") == "true");
        int engine = 0;
        Number(m, "engine", &engine);
        ghost::OnGhostSettings(human, speed, safe, engine);
    } else if (type == "focus") {
        auto it = m.find("where");
        browser::SetUrlInputFocused(it != m.end() && it->second == "url");
    } else if (type == "reload")
        browser::Reload();
    else if (type == "stop")
        browser::Stop();
    else if (type == "url") {
        overlay::SwitchApp("browser");
        browser::LoadInBrowser(m["value"]);
    } else if (type == "search-home")
        overlay::SwitchApp("browser");
    else if (type == "window") {
        if (m["action"] == "hide")
            overlay::Hide();
        else if (m["action"] == "fullscreen")
            overlay::SetFullscreen();
    } else if (type == "pill") {
        if (m["which"] == "mode")
            input::CycleKeyMode();
        else if (m["which"] == "ghost")
            input::ToggleGhostMode();
    } else if (type == "drag") {
        int edges = 0;
        if (m["kind"] == "move")
            overlay::BeginExternalDrag(true, 0);
        else if (m["kind"] == "resize" && Number(m, "edges", &edges) && edges > 0 && edges <= 15)
            overlay::BeginExternalDrag(false, edges);
    } else if (type == "dblclick-handle")
        overlay::ToggleHeight();
    else if (type == "popup-close")
        browser::ClosePopup();
    else
        Log("UI", "Unknown message type '%s'", type.c_str());
}
}  // namespace ui
}  // namespace cronq
