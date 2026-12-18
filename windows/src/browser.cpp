#include "browser.h"

#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <vector>

#include "browser_logic.h"
#include "recovery_logic.h"
#include <map>
#include "config.h"
#include "jsonlite.h"
#include "key_translate.h"
#include "overlay.h"
#include "snap_logic.h"
#include "image_logic.h"
#include "image_codec.h"
#include "ui_bridge.h"
#include "theme.h"
#include <fstream>
#include <sstream>
#ifdef CRONQ_WEBVIEW2
#include "com_support.h"
#include <dcomp.h>
#include <wincodec.h>
#include <windowsx.h>
#endif

namespace cronq {
namespace browser {
namespace {
std::string g_failure;
[[maybe_unused]] bool g_shuttingDown = true;  // Used only by WebView2-enabled builds.
[[maybe_unused]] HWND g_parent = nullptr;
std::string g_app = "home";
bool g_compositionRequested = false;
bool g_secondaryRequested = false;
#ifdef CRONQ_WEBVIEW2
constexpr int kUi = 0, kBrowser = 1, kChat = 2, kClaude = 3, kGemini = 4, kPopup = 5;
struct View {
    HWND host = nullptr;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2CompositionController> compController;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompRoot;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<ICoreWebView2> core;
    std::vector<std::function<void()>> detach;
    unsigned generation = 0;
    bool creating = false, loading = false, scriptReady = true, trackingMouse = false;
    std::string uri, title, pending;
};
struct PendingPopup {
    ComPtr<ICoreWebView2NewWindowRequestedEventArgs> args;
    ComPtr<ICoreWebView2Deferral> deferral;
    bool completed = false;
    void Complete() {
        if (!completed) {
            completed = true;
            if (deferral) {
                HRESULT hr = deferral->Complete();
                if (FAILED(hr)) LogErr("BROWSER", "popup Complete hr=0x%08lX", hr);
            }
            args.Reset();
            deferral.Reset();
        }
    }
};
struct State {
    ComPtr<ICoreWebView2Environment> environment;
    ComPtr<IDCompositionDevice> dcompDevice;
    ComPtr<IDCompositionEffectGroup> dcompOpacity;
    std::array<View, 6> views;
    std::shared_ptr<PendingPopup> popup;
    HMODULE loader = nullptr;
    RECT slot{};
    bool slotValid = false, uiLoaded = false, contentStarted = false, muted = false;
    // The browser view (its own renderer + home page download) is created on first use only; once
    // used it is kept and recreated after crashes.
    bool browserWanted = false;
    int activeIndex = kBrowser;
    unsigned environmentGeneration = 0;
    bool ghost = false;
    bool compositionHosting = false;
} g;

bool Check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        LogErr("BROWSER", "%s hr=0x%08lX", operation, hr);
        return false;
    }
    return true;
}
struct ComString {
    LPWSTR p = nullptr;
    ~ComString() { CoTaskMemFree(p); }
    std::string Text() const { return p ? Narrow(p) : std::string(); }
};
bool Live(int i, unsigned gen) { return !g_shuttingDown && g.views[i].generation == gen && g.views[i].core; }
int ActiveIndex() { return g.activeIndex; }
View& Active() { return g.views[ActiveIndex()]; }
void UpdateLayout();
void CreateView(int i);
void CloseView(int i) {
    auto& v = g.views[i];
    ++v.generation;
    v.creating = false;
    v.trackingMouse = false;
    for (auto& remove : v.detach) remove();
    v.detach.clear();
    if (v.compController) Check(v.compController->put_RootVisualTarget(nullptr), "clear RootVisualTarget");
    if (v.controller) Check(v.controller->Close(), "controller Close");
    v.compController.Reset();
    v.dcompVisual.Reset();
    v.dcompRoot.Reset();
    v.dcompTarget.Reset();
    v.core.Reset();
    v.controller.Reset();
    if (g.dcompDevice) g.dcompDevice->Commit();
    if (v.host) DestroyWindow(v.host);
    v.host = nullptr;
    v.loading = false;
    v.uri.clear();
    v.title.clear();
}
// ---- recovery pacing: a crash loop (bad GPU driver, broken runtime) must not spin the CPU.
constexpr unsigned kRecoverNow = 0x100;  // wParam flag: a delayed recovery whose wait is over
recovery_logic::Backoff g_recoverBackoff[6] = {  // views 0-4, 5 = whole environment
    {0, 2000, 60000, 30000}, {0, 2000, 60000, 30000}, {0, 2000, 60000, 30000},
    {0, 2000, 60000, 30000}, {0, 2000, 60000, 30000}, {0, 2000, 60000, 30000}};
std::map<UINT_PTR, std::pair<unsigned, unsigned>> g_delayedRecover;  // timer -> (index, generation)
recovery_logic::Backoff g_initBackoff(5000, 10000, 120000, 600000);
UINT_PTR g_retryTimer = 0;
HWND g_retryParent = nullptr;

void CALLBACK DelayedRecoverProc(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    auto it = g_delayedRecover.find(id);
    if (it == g_delayedRecover.end()) return;
    const auto request = it->second;
    g_delayedRecover.erase(it);
    if (g_parent) PostMessageW(g_parent, WM_CRONQ_BROWSER_RECOVER, request.first | kRecoverNow, request.second);
}
void CancelDelayedRecoveries() {
    for (const auto& entry : g_delayedRecover) KillTimer(nullptr, entry.first);
    g_delayedRecover.clear();
}
void CALLBACK RetryInitProc(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    g_retryTimer = 0;
    HWND parent = g_retryParent;
    g_retryParent = nullptr;
    if (!parent || !g_shuttingDown) return;
    Log("BROWSER", "Retrying WebView2 start-up.");
    Init(parent);
    overlay::QueueDraw();
}

void Fail(const char* operation, HRESULT hr) {
    g_shuttingDown = true;
    LogErr("BROWSER", "WebView2 unavailable: %s hr=0x%08lX", operation, hr);
    g_failure =
        hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
            ? "WebView2 runtime not installed. Get it at https://go.microsoft.com/fwlink/p/?LinkId=2124703"
            : "WebView2 unavailable. See cronq.log; install Microsoft Edge WebView2 Runtime.";
    ui::Reset();
    g.uiLoaded = false;
    if (g.popup) {
        g.popup->Complete();
        g.popup.reset();
    }
    for (int j = 5; j >= 0; --j) CloseView(j);
    g.environment.Reset();
    g.dcompOpacity.Reset();
    g.dcompDevice.Reset();
    g_shuttingDown = true;
    // Transient failures (runtime updating, low memory, runtime installed later) recover on their own:
    // try again after 5 s, then 10, 20 ... 120 s, instead of staying broken until Cronq restarts.
    if (g_parent && !g_retryTimer) {
        const int64_t delay = std::max<int64_t>(1000, g_initBackoff.Next(NowUs() / 1000));
        g_retryParent = g_parent;
        g_retryTimer = SetTimer(nullptr, 0, static_cast<UINT>(delay), RetryInitProc);
        Log("BROWSER", "Will retry WebView2 in %lld s.", (long long)(delay / 1000));
    }
    overlay::QueueDraw();
}
void Navigate(View& v, const std::string& uri) {
    if (!uri.empty()) {
        v.pending = uri;  // Keep a host-owned URL even if the renderer/browser dies.
        if (v.core && v.scriptReady)
            Check(v.core->Navigate(Widen(uri).c_str()), "Navigate");
    }
}
void Mute(View& v) {
    if (!v.core) return;
    ComPtr<ICoreWebView2_8> audio;
    if (Check(v.core.As(&audio), "Query audio"))
        Check(audio->put_IsMuted(g.muted ? TRUE : FALSE), "put_IsMuted");
}

template <typename Handler, typename Args, typename Add, typename Remove, typename F>
bool Bind(int i, Add add, Remove remove, F fn) {
    auto& v = g.views[i];
    unsigned gen = v.generation;
    EventRegistrationToken token{};
    auto handler =
        MakeHandler<Handler, ICoreWebView2*, Args>([i, gen, fn](ICoreWebView2*, Args args) -> HRESULT {
            if (Live(i, gen)) fn(args);
            return S_OK;
        });
    if (!Check((v.core.Get()->*add)(handler.Get(), &token), "add event handler")) return false;
    ICoreWebView2* core = v.core.Get();
    v.detach.emplace_back([core, remove, token] { Check((core->*remove)(token), "remove event handler"); });
    return true;
}
#define BIND(I, NAME, ARGS, ...)                                                 \
    Bind<ICoreWebView2##NAME##EventHandler, ARGS>(I, &ICoreWebView2::add_##NAME, \
                                                  &ICoreWebView2::remove_##NAME, __VA_ARGS__)

void PopupRequested(int source, ICoreWebView2NewWindowRequestedEventArgs* args) {
    ComString uri;
    BOOL user = FALSE;
    if (!Check(args->get_Uri(&uri.p), "popup get_Uri") ||
        !Check(args->get_IsUserInitiated(&user), "popup get_IsUserInitiated"))
        return;
    std::string text = uri.Text();
    // Hosts only: full URLs (conversation ids, search terms, tokens) never go into the log.
    Log("BROWSER", "NewWindowRequested host='%s' isUserInitiated=%d", browser_logic::ExtractHost(text).c_str(), user);
    if (!browser_logic::IsAuthUri(text) && user && !text.empty() && text != "about:blank") {
        if (Check(args->put_Handled(TRUE), "popup handled")) Navigate(g.views[source], text);
        return;
    }
    if (!Check(args->put_Handled(TRUE), "popup handled")) return;
    ClosePopup();
    auto pending = std::make_shared<PendingPopup>();
    pending->args = args;
    if (!Check(args->GetDeferral(pending->deferral.ReleaseAndGetAddressOf()), "popup GetDeferral")) return;
    g.popup = pending;
    CreateView(kPopup);
    ui::PushState();
}

bool ConfigureView(int i) {
    auto& v = g.views[i];
    ComPtr<ICoreWebView2Settings> settings;
    if (!Check(v.core->get_Settings(settings.ReleaseAndGetAddressOf()), "get_Settings")) return false;
    ComPtr<ICoreWebView2Settings2> settings2;
    if (!Check(settings.As(&settings2), "Query settings2")) return false;
    // Use the runtime's current identity for ChatGPT/auth, rather than an old
    // Android Chrome UA paired with Windows Edge client hints.
    if ((i == kBrowser && !Check(settings2->put_UserAgent(Widen(config::Get().userAgent).c_str()), "put_UserAgent")) ||
        !Check(settings->put_IsStatusBarEnabled(FALSE), "put_IsStatusBarEnabled"))
        return false;
    // The UI host is trusted; remote content never receives the native bridge.
    if (!Check(settings->put_IsWebMessageEnabled(i == kUi ? TRUE : FALSE), "put_IsWebMessageEnabled"))
        return false;
    // Native browser chrome (menus, DevTools, autofill/password bubbles, dialogs, prompts) is drawn
    // in separate msedgewebview2.exe windows. Windows only lets a process exclude its *own* windows
    // from capture, so those would show up in recordings and screen shares: turn them all off.
    Check(settings->put_AreDefaultContextMenusEnabled(FALSE), "put_AreDefaultContextMenusEnabled");
    Check(settings->put_AreDevToolsEnabled(FALSE), "put_AreDevToolsEnabled");
    Check(settings->put_AreDefaultScriptDialogsEnabled(FALSE), "put_AreDefaultScriptDialogsEnabled");
    {
        ComPtr<ICoreWebView2Settings3> settings3;
        if (SUCCEEDED(settings.As(&settings3)))  // Ctrl+F find bar, Ctrl+P print, F12 ... (editing keys stay)
            Check(settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE), "put_AreBrowserAcceleratorKeysEnabled");
        ComPtr<ICoreWebView2Settings4> settings4;
        if (SUCCEEDED(settings.As(&settings4))) {
            Check(settings4->put_IsGeneralAutofillEnabled(FALSE), "put_IsGeneralAutofillEnabled");
            Check(settings4->put_IsPasswordAutosaveEnabled(FALSE), "put_IsPasswordAutosaveEnabled");
        }
    }
    ComPtr<ICoreWebView2Controller2> controller2;
    if (!Check(v.controller.As(&controller2), "Query controller2") ||
        !Check(controller2->put_DefaultBackgroundColor({255, 0, 0, 0}), "put_DefaultBackgroundColor"))
        return false;
    auto cdpFocusHandler =
        MakeHandler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler, HRESULT, PCWSTR>(
            [](HRESULT hr, PCWSTR) -> HRESULT {
                Check(hr, "CDP input completion");
                return S_OK;
            });
    v.core->CallDevToolsProtocolMethod(L"Emulation.setFocusEmulationEnabled", L"{\"enabled\":true}",
                                       cdpFocusHandler.Get());
    bool ok = true;

    ok &= BIND(i, NavigationStarting, ICoreWebView2NavigationStartingEventArgs*, [i](auto* a) {
        ComString uri;
        if (!Check(a->get_Uri(&uri.p), "navigation get_Uri")) return;
        const auto text = uri.Text();
        if (i == kUi && text != "https://cronq.ui/index.html") {
            Check(a->put_Cancel(TRUE), "block UI navigation");
            return;
        }
        if (i == kChat && !text.empty() && !browser_logic::IsAuthUri(text) &&
            !browser_logic::IsDomainAllowedForChatGpt(text, config::Get().chatgptAllowlist)) {
            Check(a->put_Cancel(TRUE), "divert navigation");
            Log("BROWSER", "ChatGPT navigating to external host '%s' -> Diverting to Browser app.",
                browser_logic::ExtractHost(text).c_str());
            overlay::SwitchApp("browser");
            LoadInBrowser(text);
            return;
        }
        if (i == kUi) ui::Reset();
        g.views[i].loading = true;
        ui::PushState();
    });
    ok &= BIND(i, NavigationCompleted, ICoreWebView2NavigationCompletedEventArgs*, [i](auto* a) {
        BOOL success = FALSE;
        Check(a->get_IsSuccess(&success), "navigation get_IsSuccess");
        g.views[i].loading = false;
        RefreshAppearance();
        if (!success) {
            COREWEBVIEW2_WEB_ERROR_STATUS status{};
            Check(a->get_WebErrorStatus(&status), "get_WebErrorStatus");
            LogErr("BROWSER", "NavigationCompleted view=%d status=%d", i, int(status));
        }
        if (i == kUi) {
            if (!success) {
                Fail("UI NavigationCompleted", E_FAIL);
                return;
            }
            g.uiLoaded = true;
            if (!g.contentStarted) {
                g.contentStarted = true;
                CreateView(kChat);  // preloaded so ChatGPT opens instantly
                CreateView(kClaude);  // preloaded so Claude opens instantly
                CreateView(kGemini);  // preloaded so Gemini opens instantly
                if (g.browserWanted) CreateView(kBrowser);
            }
        }
        UpdateLayout();
        ui::PushState();
    });
    ok &= BIND(i, SourceChanged, ICoreWebView2SourceChangedEventArgs*, [i](auto*) {
        ComString uri;
        if (Check(g.views[i].core->get_Source(&uri.p), "get_Source")) g.views[i].uri = uri.Text();
        ui::PushState();
    });
    ok &= BIND(i, DocumentTitleChanged, IUnknown*, [i](auto*) {
        ComString title;
        if (Check(g.views[i].core->get_DocumentTitle(&title.p), "get_DocumentTitle"))
            g.views[i].title = title.Text();
        ui::PushState();
    });
    ok &= BIND(i, HistoryChanged, IUnknown*, [](auto*) { ui::PushState(); });
    // Default dialogs are off: an unhandled alert/confirm/prompt is dismissed. Leaving a page
    // (beforeunload) is allowed so navigation never gets stuck behind an invisible question.
    ok &= BIND(i, ScriptDialogOpening, ICoreWebView2ScriptDialogOpeningEventArgs*, [](auto* a) {
        COREWEBVIEW2_SCRIPT_DIALOG_KIND kind{};
        if (Check(a->get_Kind(&kind), "dialog get_Kind") && kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD)
            Check(a->Accept(), "dialog Accept");
    });
    // Permission prompts are native bubbles too: decide silently instead of asking.
    ok &= BIND(i, PermissionRequested, ICoreWebView2PermissionRequestedEventArgs*, [i](auto* a) {
        COREWEBVIEW2_PERMISSION_KIND kind{};
        Check(a->get_PermissionKind(&kind), "permission get_PermissionKind");
        const bool allow = (i == kChat || i == kClaude || i == kGemini) && kind == COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ;
        Check(a->put_State(allow ? COREWEBVIEW2_PERMISSION_STATE_ALLOW : COREWEBVIEW2_PERMISSION_STATE_DENY),
              "permission put_State");
        if (!allow) {
            Log("BROWSER", "Denied permission kind=%d in view=%d", int(kind), i);
            overlay::ShowToast("Blocked a site permission request");
        }
    });
    ok &= BIND(i, ProcessFailed, ICoreWebView2ProcessFailedEventArgs*, [i](auto* a) {
        COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
        Check(a->get_ProcessFailedKind(&kind), "get_ProcessFailedKind");
        ComPtr<ICoreWebView2ProcessFailedEventArgs2> more;
        int exitCode = 0;
        if (Check(a->QueryInterface(__uuidof(ICoreWebView2ProcessFailedEventArgs2),
                                    reinterpret_cast<void**>(more.ReleaseAndGetAddressOf())),
                  "Query process failure args"))
            Check(more->get_ExitCode(&exitCode), "get_ExitCode");
        LogErr("BROWSER", "ProcessFailed view=%d kind=%d exit=%d", i, int(kind), exitCode);
        // Recover outside this COM callback. Reload cannot revive a dead browser
        // process, and closing controllers inside an event is reentrant.
        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
            PostMessageW(g_parent, WM_CRONQ_BROWSER_RECOVER, 6, g.environmentGeneration);
        else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
                 kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE)
            PostMessageW(g_parent, WM_CRONQ_BROWSER_RECOVER, i, g.views[i].generation);
    });
    if (i == kBrowser || i == kChat || i == kClaude || i == kGemini)
        ok &= BIND(i, NewWindowRequested, ICoreWebView2NewWindowRequestedEventArgs*,
                   [i](auto* a) { PopupRequested(i, a); });
    if (i == kPopup) ok &= BIND(i, WindowCloseRequested, IUnknown*, [](auto*) { ClosePopup(); });
    if (i == kUi) {
        ComPtr<ICoreWebView2_3> virtualHost;
        if (!Check(v.core.As(&virtualHost), "Query virtual host")) return false;
        wchar_t exe[32768];
        DWORD count = GetModuleFileNameW(nullptr, exe, 32768);
        if (!count || count >= 32768) return false;
        std::wstring folder(exe, count);
        folder = folder.substr(0, folder.find_last_of(L"\\/")) + L"\\ui";
        for (const auto* file : {L"index.html", L"cronq.css", L"cronq.js"}) {
            const auto path = folder + L"\\" + file;
            DWORD attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
                LogErr("BROWSER", "Missing UI asset '%s'", Narrow(path).c_str());
                return false;
            }
        }
        if (!Check(virtualHost->SetVirtualHostNameToFolderMapping(
                       L"cronq.ui", folder.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW),
                   "SetVirtualHostNameToFolderMapping"))
            return false;
        ok &= BIND(i, WebMessageReceived, ICoreWebView2WebMessageReceivedEventArgs*, [](auto* a) {
            ComString source, text;
            if (!Check(a->get_Source(&source.p), "message get_Source") ||
                source.Text() != "https://cronq.ui/index.html")
                return;
            if (Check(a->get_WebMessageAsJson(&text.p), "get_WebMessageAsJson")) ui::OnMessage(text.Text());
        });
    }
    if (i != kUi) {
        ComPtr<ICoreWebView2_4> core4;
        if (SUCCEEDED(v.core.As(&core4))) {
            unsigned gen = v.generation;
            EventRegistrationToken token{};
            auto handler = MakeHandler<ICoreWebView2DownloadStartingEventHandler, ICoreWebView2*,
                                       ICoreWebView2DownloadStartingEventArgs*>(
                [i, gen](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* a) -> HRESULT {
                    if (!Live(i, gen)) return S_OK;
                    Check(a->put_Handled(TRUE), "download put_Handled");  // no download bubble; file still saves
                    overlay::ShowToast("Download saved to your Downloads folder");
                    return S_OK;
                });
            if (Check(core4->add_DownloadStarting(handler.Get(), &token), "add_DownloadStarting")) {
                ICoreWebView2_4* raw = core4.Get();
                raw->AddRef();
                v.detach.emplace_back([raw, token] {
                    Check(raw->remove_DownloadStarting(token), "remove_DownloadStarting");
                    raw->Release();
                });
            }
        }
        // Chat gets this inside its own combined script (registered before its first navigation).
        if (i != kChat)
            Check(v.core->AddScriptToExecuteOnDocumentCreated(Widen(browser_logic::NoTooltipScript()).c_str(), nullptr),
                  "AddScript no-tooltips");
    }
    Mute(v);
    return ok;
}

View* FindViewByHost(HWND hwnd) {
    for (auto& v : g.views) {
        if (v.host == hwnd) return &v;
    }
    return nullptr;
}

COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS MouseVirtualKeys(WPARAM keyState) {
    return static_cast<COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS>(keyState & 0x7F);
}

bool EnsureDcompDevice() {
    if (g.dcompDevice) return true;
    static HMODULE dcompMod = LoadLibraryW(L"dcomp.dll");
    using CreateFn = HRESULT(STDAPICALLTYPE*)(IDXGIDevice*, REFIID, void**);
    static CreateFn createFn =
        dcompMod ? reinterpret_cast<CreateFn>(GetProcAddress(dcompMod, "DCompositionCreateDevice")) : nullptr;
    if (!createFn) {
        LogErr("BROWSER", "dcomp.dll / DCompositionCreateDevice unavailable");
        return false;
    }
    return Check(createFn(nullptr, IID_PPV_ARGS(g.dcompDevice.ReleaseAndGetAddressOf())),
                 "DCompositionCreateDevice");
}

bool HandleCompositionMouse(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    View* v = FindViewByHost(hwnd);
    if (!v || !v->compController) return false;
    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!v->trackingMouse) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                if (TrackMouseEvent(&tme)) v->trackingMouse = true;
            }
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            v->compController->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE,
                                              MouseVirtualKeys(GET_KEYSTATE_WPARAM(wp)), 0, pt);
            *result = 0;
            return true;
        }
        case WM_MOUSELEAVE:
            v->trackingMouse = false;
            v->compController->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE,
                                              COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, {0, 0});
            *result = 0;
            return true;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            const auto kind = msg == WM_MOUSEWHEEL ? COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL
                                                   : COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL;
            const UINT32 delta = static_cast<UINT32>(static_cast<INT32>(GET_WHEEL_DELTA_WPARAM(wp)));
            v->compController->SendMouseInput(kind, MouseVirtualKeys(GET_KEYSTATE_WPARAM(wp)), delta, pt);
            *result = 0;
            return true;
        }
        default:
            break;
    }

    struct ButtonEvent {
        UINT msg;
        COREWEBVIEW2_MOUSE_EVENT_KIND kind;
        int captureDelta;  // +1 press, -1 release, 0 dblclk
        bool isXButton;
    };
    static const ButtonEvent kButtons[] = {
        {WM_LBUTTONDOWN, COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN, 1, false},
        {WM_LBUTTONUP, COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP, -1, false},
        {WM_LBUTTONDBLCLK, COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOUBLE_CLICK, 0, false},
        {WM_RBUTTONDOWN, COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN, 1, false},
        {WM_RBUTTONUP, COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP, -1, false},
        {WM_RBUTTONDBLCLK, COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOUBLE_CLICK, 0, false},
        {WM_MBUTTONDOWN, COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN, 1, false},
        {WM_MBUTTONUP, COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP, -1, false},
        {WM_MBUTTONDBLCLK, COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOUBLE_CLICK, 0, false},
        {WM_XBUTTONDOWN, COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOWN, 1, true},
        {WM_XBUTTONUP, COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_UP, -1, true},
        {WM_XBUTTONDBLCLK, COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOUBLE_CLICK, 0, true},
    };
    for (const auto& b : kButtons) {
        if (b.msg != msg) continue;
        const WPARAM keys = GET_KEYSTATE_WPARAM(wp);
        const UINT32 mouseData = b.isXButton ? static_cast<UINT32>(GET_XBUTTON_WPARAM(wp)) : 0;
        if (b.captureDelta > 0 && GetCapture() != hwnd) SetCapture(hwnd);
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        v->compController->SendMouseInput(b.kind, MouseVirtualKeys(keys), mouseData, pt);
        if (b.captureDelta < 0 && GetCapture() == hwnd &&
            !(keys & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2))) {
            ReleaseCapture();
        }
        *result = b.isXButton ? TRUE : 0;
        return true;
    }
    return false;
}

LRESULT CALLBACK ViewHostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        RECT r;
        GetClientRect(hwnd, &r);
        if (theme::IsCamouflage() || (g.compositionHosting && overlay::GetOpacity() < 0.999)) {
            FillRect(reinterpret_cast<HDC>(wp), &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
        auto bg = theme::Get().background;
        HBRUSH brush = CreateSolidBrush(RGB(bg.r, bg.g, bg.b));
        FillRect(reinterpret_cast<HDC>(wp), &r, brush);
        DeleteObject(brush);
        return 1;
    }
    if (g.compositionHosting) {
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (msg == WM_CAPTURECHANGED) {
            if (View* v = FindViewByHost(hwnd)) v->trackingMouse = false;
            return 0;
        }
        if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
            HCURSOR cur = nullptr;
            if (!config::Get().hideFromCapture) {
                if (View* v = FindViewByHost(hwnd); v && v->compController &&
                    SUCCEEDED(v->compController->get_Cursor(&cur)) && cur) {
                    SetCursor(cur);
                    return TRUE;
                }
            }
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        LRESULT mouseRes = 0;
        if (HandleCompositionMouse(hwnd, msg, wp, lp, &mouseRes)) return mouseRes;
    } else if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void FinishCreateView(int i) {
    auto& view = g.views[i];
    view.scriptReady = (i != kChat && i != kClaude && i != kGemini);
    if (!Check(view.controller->put_IsVisible(FALSE), "initial visibility") ||
        !Check(view.controller->get_CoreWebView2(view.core.ReleaseAndGetAddressOf()), "get_CoreWebView2") ||
        !ConfigureView(i)) {
        Fail("ConfigureView", E_FAIL);
        return;
    }
    Log("BROWSER", "Controller created view=%d", i);
    RefreshAppearance();
    ResizeHost();
    if (i == kPopup) {
        auto pending = g.popup;
        if (pending && pending->args) {
            Check(pending->args->put_NewWindow(view.core.Get()), "popup put_NewWindow");
            pending->Complete();
        }
        g.popup.reset();
    } else if (i == kChat || i == kClaude || i == kGemini) {
        const unsigned gen = view.generation;
        const int targetIdx = i;
        const std::string defaultUrl = (targetIdx == kGemini)   ? "https://gemini.google.com"
                                     : (targetIdx == kClaude)   ? "https://claude.ai"
                                                                : "https://chatgpt.com";
        auto scriptDone = MakeHandler<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler,
                                      HRESULT, LPCWSTR>([gen, targetIdx, defaultUrl](HRESULT result, LPCWSTR) -> HRESULT {
            if (!Live(targetIdx, gen)) return S_OK;
            Check(result, "AddScript completed");
            auto& cv = g.views[targetIdx];
            cv.scriptReady = true;
            std::string url = cv.pending.empty() ? defaultUrl : cv.pending;
            cv.pending.clear();
            Navigate(cv, url);
            return S_OK;
        });
        std::string script = (targetIdx == kClaude || targetIdx == kGemini)
            ? (browser_logic::NoTooltipScript() + ";" + theme::WebScript())
            : (browser_logic::ChatGptUserScript() + ";" + browser_logic::NoTooltipScript() + ";" + theme::WebScript());
        HRESULT hr = view.core->AddScriptToExecuteOnDocumentCreated(Widen(script).c_str(), scriptDone.Get());
        if (!Check(hr, "AddScriptToExecuteOnDocumentCreated")) {
            view.scriptReady = true;
            Navigate(view, view.pending.empty() ? defaultUrl : view.pending);
        }
    } else {
        std::string url = i == kUi               ? "https://cronq.ui/index.html"
                          : view.pending.empty() ? config::Get().homeUrl
                                                 : view.pending;
        view.pending.clear();
        Navigate(view, url);
    }
    UpdateLayout();
    ui::PushState();
}

void CreateView(int i) {
    if (g_shuttingDown || !g.environment || g.views[i].creating || g.views[i].controller) return;
    auto& v = g.views[i];
    v.creating = true;
    unsigned gen = ++v.generation;
    // Give each controller its own native host. Sibling WebView2 controllers
    // sharing one parent can reorder their internal child HWNDs when resized,
    // leaving the full-window black UI surface above the remote page.
    WNDCLASSW hostClass{};
    hostClass.style = CS_DBLCLKS;
    hostClass.hInstance = GetModuleHandleW(nullptr);
    hostClass.lpszClassName = L"CronqWebViewHost";
    hostClass.lpfnWndProc = ViewHostProc;
    RegisterClassW(&hostClass);
    v.host = CreateWindowExW(WS_EX_NOACTIVATE, L"CronqWebViewHost", L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                             0, 0, 1, 1, g_parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!v.host) {
        Fail("Create view host", HRESULT_FROM_WIN32(GetLastError()));
        return;
    }
    Log("BROWSER", "Creating controller view=%d generation=%u%s", i, gen,
        g.compositionHosting ? " (composition)" : "");
    if (g.compositionHosting) {
        if (!EnsureDcompDevice()) {
            Fail("EnsureDcompDevice", E_FAIL);
            return;
        }
        ComPtr<ICoreWebView2Environment3> env3;
        HRESULT qhr = g.environment.As(&env3);
        if (FAILED(qhr) || !env3) {
            Fail("Query ICoreWebView2Environment3", FAILED(qhr) ? qhr : E_NOINTERFACE);
            return;
        }
        auto compHandler = MakeHandler<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler,
                                       HRESULT, ICoreWebView2CompositionController*>(
            [i, gen](HRESULT hr, ICoreWebView2CompositionController* comp) -> HRESULT {
                if (g_shuttingDown || g.views[i].generation != gen) {
                    if (comp) {
                        ComPtr<ICoreWebView2Controller> stale;
                        if (SUCCEEDED(comp->QueryInterface(IID_PPV_ARGS(stale.ReleaseAndGetAddressOf()))) && stale)
                            Check(stale->Close(), "stale controller Close");
                    }
                    return S_OK;
                }
                auto& view = g.views[i];
                view.creating = false;
                if (FAILED(hr) || !comp) {
                    Fail("CreateCoreWebView2CompositionController", FAILED(hr) ? hr : E_POINTER);
                    return S_OK;
                }
                view.compController = comp;
                if (!Check(comp->QueryInterface(IID_PPV_ARGS(view.controller.ReleaseAndGetAddressOf())),
                           "Query ICoreWebView2Controller")) {
                    Fail("Query ICoreWebView2Controller", E_NOINTERFACE);
                    return S_OK;
                }
                if (!Check(g.dcompDevice->CreateTargetForHwnd(view.host, TRUE,
                                                              view.dcompTarget.ReleaseAndGetAddressOf()),
                           "CreateTargetForHwnd") ||
                    !Check(g.dcompDevice->CreateVisual(view.dcompRoot.ReleaseAndGetAddressOf()),
                           "CreateVisual root") ||
                    !Check(g.dcompDevice->CreateVisual(view.dcompVisual.ReleaseAndGetAddressOf()),
                           "CreateVisual") ||
                    !Check(view.dcompRoot->AddVisual(view.dcompVisual.Get(), FALSE, nullptr), "dcomp AddVisual") ||
                    !Check(view.dcompTarget->SetRoot(view.dcompRoot.Get()), "dcomp SetRoot") ||
                    !Check(view.compController->put_RootVisualTarget(view.dcompVisual.Get()),
                           "put_RootVisualTarget") ||
                    (g.dcompOpacity ? !Check(view.dcompRoot->SetEffect(g.dcompOpacity.Get()), "SetEffect") : false) ||
                    !Check(g.dcompDevice->Commit(), "dcomp Commit")) {
                    Fail("AttachCompositionVisual", E_FAIL);
                    return S_OK;
                }
                EventRegistrationToken cursorToken{};
                auto cursorHandler = MakeHandler<ICoreWebView2CursorChangedEventHandler,
                                                 ICoreWebView2CompositionController*, IUnknown*>(
                    [i, gen](ICoreWebView2CompositionController* sender, IUnknown*) -> HRESULT {
                        if (!Live(i, gen) || !sender) return S_OK;
                        POINT pt{};
                        if (GetCursorPos(&pt) && WindowFromPoint(pt) == g.views[i].host) {
                            HCURSOR cur = nullptr;
                            if (!config::Get().hideFromCapture &&
                                SUCCEEDED(sender->get_Cursor(&cur)) && cur) {
                                SetCursor(cur);
                            } else {
                                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                            }
                        }
                        return S_OK;
                    });
                if (Check(view.compController->add_CursorChanged(cursorHandler.Get(), &cursorToken),
                          "add_CursorChanged")) {
                    ICoreWebView2CompositionController* raw = view.compController.Get();
                    raw->AddRef();
                    view.detach.emplace_back([raw, cursorToken] {
                        Check(raw->remove_CursorChanged(cursorToken), "remove_CursorChanged");
                        raw->Release();
                    });
                }
                FinishCreateView(i);
                return S_OK;
            });
        HRESULT hr = env3->CreateCoreWebView2CompositionController(v.host, compHandler.Get());
        if (FAILED(hr)) Fail("CreateCoreWebView2CompositionController start", hr);
        return;
    }

    auto handler = MakeHandler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT,
                               ICoreWebView2Controller*>([i, gen](
                                                             HRESULT hr,
                                                             ICoreWebView2Controller* controller) -> HRESULT {
        if (g_shuttingDown || g.views[i].generation != gen) {
            if (controller) Check(controller->Close(), "stale controller Close");
            return S_OK;
        }
        auto& view = g.views[i];
        view.creating = false;
        if (FAILED(hr) || !controller) {
            Fail("CreateCoreWebView2Controller", FAILED(hr) ? hr : E_POINTER);
            return S_OK;
        }
        view.controller = controller;
        FinishCreateView(i);
        return S_OK;
    });
    HRESULT hr = g.environment->CreateCoreWebView2Controller(v.host, handler.Get());
    if (FAILED(hr)) Fail("CreateCoreWebView2Controller start", hr);
}
void UpdateLayout() {
    if (g_shuttingDown) return;
    RECT client{};
    GetClientRect(g_parent, &client);
    for (int i = 0; i < 6; ++i) {
        auto& v = g.views[i];
        if (!v.controller) continue;
        bool visible = g.muted ? false
                     : i == kUi ? g.uiLoaded
                                : (g.uiLoaded && g.slotValid &&
                                   (i == kPopup ? bool(v.core)
                                                : !HasPopup() && ((i == kBrowser && g_app == "browser") ||
                                                                  (i == kChat && g_app == "chatgpt") || (i == kClaude && g_app == "claude") || (i == kGemini && g_app == "gemini"))));
        const RECT placement = i == kUi ? client : g.slot;
        const int width = placement.right - placement.left;
        const int height = placement.bottom - placement.top;
        LONG_PTR ex = GetWindowLongPtrW(v.host, GWL_EXSTYLE);
        if (g.ghost) ex |= WS_EX_TRANSPARENT;
        else ex &= ~(LONG_PTR)WS_EX_TRANSPARENT;
        SetWindowLongPtrW(v.host, GWL_EXSTYLE, ex);
        SetWindowPos(v.host, i == kUi ? HWND_BOTTOM : HWND_TOP,
                     placement.left, placement.top, width, height,
                     SWP_NOACTIVATE | SWP_FRAMECHANGED | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
        RECT bounds{0, 0, width, height};
        Check(v.controller->put_Bounds(bounds), "put_Bounds");
        Check(v.controller->put_IsVisible((visible && !g.ghost) ? TRUE : FALSE), "put_IsVisible");
    }
    if (g.compositionHosting && g.dcompDevice) g.dcompDevice->Commit();
}
#endif
}  // namespace

void RefreshAppearance() {
#ifdef CRONQ_WEBVIEW2
    const auto& p=theme::Get();
    for (int i=0; i<6; ++i) {
        auto& v=g.views[i];
        if (!v.core || !v.controller) continue;
        ComPtr<ICoreWebView2Controller2> background;
        auto bg=p.background;
        if (SUCCEEDED(v.controller.As(&background)))
            background->put_DefaultBackgroundColor(theme::IsCamouflage() ? COREWEBVIEW2_COLOR{0, 0, 0, 0} : COREWEBVIEW2_COLOR{255, static_cast<BYTE>(bg.r), static_cast<BYTE>(bg.g), static_cast<BYTE>(bg.b)});
        InvalidateRect(v.host,nullptr,TRUE);
        ComPtr<ICoreWebView2_13> core13;
        ComPtr<ICoreWebView2Profile> profile;
        if (SUCCEEDED(v.core.As(&core13)) && SUCCEEDED(core13->get_Profile(profile.ReleaseAndGetAddressOf())))
            Check(profile->put_PreferredColorScheme(p.light ? COREWEBVIEW2_PREFERRED_COLOR_SCHEME_LIGHT : COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK), "profile color scheme");
        if (i==kChat) Check(v.core->ExecuteScript(Widen(theme::WebScript()).c_str(),nullptr),"ChatGPT appearance");
    }
#endif
}
bool Init(HWND parent) {
    g_parent = parent;
    g_shuttingDown = false;
    g_app = overlay::CurrentApp();
    g_failure.clear();
#ifdef CRONQ_WEBVIEW2
    g.compositionHosting = g_compositionRequested;
    g.slotValid = g.uiLoaded = g.contentStarted = false;
    g.muted = !overlay::IsVisible();
    wchar_t exe[32768];
    DWORD count = GetModuleFileNameW(nullptr, exe, 32768);
    if (!count || count >= 32768) {
        Fail("GetModuleFileNameW", E_FAIL);
        return false;
    }
    std::wstring dll(exe, count);
    dll = dll.substr(0, dll.find_last_of(L"\\/")) + L"\\WebView2Loader.dll";
    if (!g.loader) g.loader = LoadLibraryW(dll.c_str());
    if (!g.loader) {
        Fail("WebView2Loader.dll not found", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    using CreateEnvFn = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                                 ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    auto create =
        reinterpret_cast<CreateEnvFn>(GetProcAddress(g.loader, "CreateCoreWebView2EnvironmentWithOptions"));
    if (!create) {
        Fail("loader export", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    std::wstring folder = DataDir() + (g_secondaryRequested ? L"\\webview-sec" : L"\\webview");
    if (!CreateDirectoryW(folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        Fail("CreateDirectory webview", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    Log("BROWSER", "Creating environment userDataFolder='%s'", Narrow(folder).c_str());
    const unsigned environmentGeneration = ++g.environmentGeneration;
    auto handler = MakeHandler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT,
                               ICoreWebView2Environment*>(
        [environmentGeneration](HRESULT hr, ICoreWebView2Environment* environment) -> HRESULT {
            if (g_shuttingDown || g.environmentGeneration != environmentGeneration) return S_OK;
            Log("BROWSER", "Environment callback hr=0x%08lX", hr);
            if (FAILED(hr) || !environment) {
                Fail("environment callback", FAILED(hr) ? hr : E_POINTER);
                return S_OK;
            }
            g.environment = environment;
            CreateView(kUi);
            return S_OK;
        });
    HRESULT hr = create(nullptr, folder.c_str(), nullptr, handler.Get());
    if (FAILED(hr)) {
        Fail("CreateCoreWebView2EnvironmentWithOptions", hr);
        return false;
    }
    return true;
#else
    g_failure = "WebView2 unavailable: this build has browser support disabled.";
    LogErr("BROWSER", "%s", g_failure.c_str());
    return false;
#endif
}
void Cleanup() {
    g_shuttingDown = true;
    ui::Reset();
#ifdef CRONQ_WEBVIEW2
    CancelDelayedRecoveries();
    if (g_retryTimer) KillTimer(nullptr, g_retryTimer);
    g_retryTimer = 0;
    g_retryParent = nullptr;
    if (g.popup) {
        g.popup->Complete();
        g.popup.reset();
    }
    for (int i = 5; i >= 0; --i) CloseView(i);
    g.environment.Reset();
    g.dcompDevice.Reset();
    // DECISION: keep the loader mapped until process exit: pending COM callbacks may still use its code.
#endif
    g_parent = nullptr;
}
bool IsAvailable() {
#ifdef CRONQ_WEBVIEW2
    return !g_shuttingDown && bool(g.environment);
#else
    return false;
#endif
}
bool IsUiVisible() {
#ifdef CRONQ_WEBVIEW2
    return !g_shuttingDown && g.uiLoaded;
#else
    return false;
#endif
}
const std::string& FailureReason() { return g_failure; }
#ifdef CRONQ_WEBVIEW2
namespace {
void EnsureBrowserView() {
    g.browserWanted = true;
    if (!g_shuttingDown && g.uiLoaded) CreateView(kBrowser);  // no-op if it exists or is being created
}
}  // namespace
#endif
void SetActiveApp(const std::string& name) {
    g_app = name;
#ifdef CRONQ_WEBVIEW2
    if (name == "browser") EnsureBrowserView();
    if (name == "chatgpt")
        g.activeIndex = kChat;
    else if (name == "claude")
        g.activeIndex = kClaude;
    else if (name != "ghost")
        g.activeIndex = kBrowser;
    g.slotValid = false;
    UpdateLayout();
#endif
}
void LoadInBrowser(const std::string& input) {
#ifdef CRONQ_WEBVIEW2
    EnsureBrowserView();
    Navigate(g.views[kBrowser], browser_logic::NormalizeInput(input, config::Get().searchUrlTemplate));
#else
    (void)input;
#endif
}
void LoadInChatGpt(const std::string& input) {
#ifdef CRONQ_WEBVIEW2
    Navigate(g.views[kChat], browser_logic::NormalizeInput(input, config::Get().searchUrlTemplate));
#else
    (void)input;
#endif
}

void LoadInClaude(const std::string& input) {
#ifdef CRONQ_WEBVIEW2
    Navigate(g.views[kClaude], browser_logic::NormalizeInput(input, config::Get().searchUrlTemplate));
#else
    (void)input;
#endif
}
void LoadInGemini(const std::string& input) {
#ifdef CRONQ_WEBVIEW2
    Navigate(g.views[kGemini], browser_logic::NormalizeInput(input, config::Get().searchUrlTemplate));
#else
    (void)input;
#endif
}
void Load(const std::string& input) {
#ifdef CRONQ_WEBVIEW2
    Navigate(Active(), browser_logic::NormalizeInput(input, config::Get().searchUrlTemplate));
#else
    (void)input;
#endif
}
void GoBack() {
#ifdef CRONQ_WEBVIEW2
    if (Active().core && CanGoBack()) Check(Active().core->GoBack(), "GoBack");
#endif
}
void GoForward() {
#ifdef CRONQ_WEBVIEW2
    BOOL yes = FALSE;
    if (Active().core && Check(Active().core->get_CanGoForward(&yes), "get_CanGoForward") && yes)
        Check(Active().core->GoForward(), "GoForward");
#endif
}
void Reload() {
#ifdef CRONQ_WEBVIEW2
    if (!Active().core || !Check(Active().core->Reload(), "Reload"))
        Recover(ActiveIndex(), Active().generation);
#endif
}
void Stop() {
#ifdef CRONQ_WEBVIEW2
    if (Active().core) Check(Active().core->Stop(), "Stop");
#endif
}
void GoHome() { LoadInBrowser(config::Get().homeUrl); }
bool CanGoBack() {
#ifdef CRONQ_WEBVIEW2
    BOOL yes = FALSE;
    return Active().core && Check(Active().core->get_CanGoBack(&yes), "get_CanGoBack") && yes;
#else
    return false;
#endif
}
bool IsLoading() {
#ifdef CRONQ_WEBVIEW2
    return Active().loading;
#else
    return false;
#endif
}
// DECISION: WebView2 has no estimated-load-progress event; report an indeterminate midpoint until completion.
double Progress() { return IsLoading() ? 0.5 : 1.0; }
std::string CurrentUri() {
#ifdef CRONQ_WEBVIEW2
    return Active().uri;
#else
    return {};
#endif
}
std::string CurrentTitle() {
#ifdef CRONQ_WEBVIEW2
    return Active().title;
#else
    return {};
#endif
}
#ifdef CRONQ_WEBVIEW2
namespace {
void SetMemoryTarget(View& v, bool low) {
    ComPtr<ICoreWebView2_19> core19;
    if (v.core && SUCCEEDED(v.core.As(&core19)))
        Check(core19->put_MemoryUsageTargetLevel(low ? COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW
                                                     : COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL),
              "put_MemoryUsageTargetLevel");
}
}  // namespace
#endif
// Hidden overlay: every view is marked not visible so Chromium throttles timers, animation and
// painting. ChatGPT keeps running (an answer can finish streaming while hidden); the browser page
// is suspended outright and asked to drop memory.
void Pause() {
#ifdef CRONQ_WEBVIEW2
    g.muted = true;
    for (auto& v : g.views) Mute(v);
    UpdateLayout();  // puts every controller to IsVisible(FALSE) while muted
    auto& browserView = g.views[kBrowser];
    if (browserView.core && !g_shuttingDown) {
        SetMemoryTarget(browserView, true);
        ComPtr<ICoreWebView2_3> core3;
        if (SUCCEEDED(browserView.core.As(&core3))) {
            auto done = MakeHandler<ICoreWebView2TrySuspendCompletedHandler, HRESULT, BOOL>(
                [](HRESULT hr, BOOL) -> HRESULT { Check(hr, "TrySuspend completed"); return S_OK; });
            Check(core3->TrySuspend(done.Get()), "TrySuspend");
        }
    }
#endif
}
void Resume() {
#ifdef CRONQ_WEBVIEW2
    g.muted = false;
    for (auto& v : g.views) Mute(v);
    SetMemoryTarget(g.views[kBrowser], false);
    ResizeHost();
    UpdateLayout();  // IsVisible(TRUE) also resumes a suspended page
#endif
}
void Recover(unsigned index, unsigned generation) {
#ifdef CRONQ_WEBVIEW2
    const bool waited = (index & kRecoverNow) != 0;
    index &= ~kRecoverNow;
    if (g_shuttingDown || index > 5) return;
    // Ignore stale notifications before they count towards the backoff.
    if (index == 5 ? (!g.environment || g.environmentGeneration != generation)
                   : g.views[index].generation != generation)
        return;
    if (!waited) {
        const int64_t delay = g_recoverBackoff[index].Next(NowUs() / 1000);
        if (delay > 0) {
            UINT_PTR timer = SetTimer(nullptr, 0, static_cast<UINT>(delay), DelayedRecoverProc);
            if (timer) {
                g_delayedRecover[timer] = {index, generation};
                LogErr("BROWSER", "Repeated failure of view %u; recovering in %lld s.", index, (long long)(delay / 1000));
                return;
            }
        }
    }
    if (index == 6) {
        // Coalesce process-failure notifications from all views in this environment.
        if (!g.environment || g.environmentGeneration != generation) return;
        for (int i : {kBrowser, kChat, kClaude, kGemini}) {
            auto& v = g.views[i];
            if (!v.uri.empty() && v.uri != "about:blank") v.pending = v.uri;
        }
        HWND parent = g_parent;
        Cleanup();
        Init(parent);  // same user-data folder: retain cookies and sign-in
        return;
    }
    if (index >= 6 || g.views[index].generation != generation) return;
    auto& v = g.views[index];
    if (index == kPopup) { ClosePopup(); return; }
    if (!v.uri.empty() && v.uri != "about:blank") v.pending = v.uri;
    if (index == kUi) { ui::Reset(); g.uiLoaded = false; }
    CloseView(index);
    CreateView(index);
#else
    (void)index;
    (void)generation;
#endif
}
void UniversalReset() {
    ClosePopup();
#ifdef CRONQ_WEBVIEW2
    CloseView(kBrowser);  // a new-like state: the browser view is created again on next use
    g.views[kBrowser].pending.clear();
    g.browserWanted = false;
    LoadInChatGpt("https://chatgpt.com");
    LoadInClaude("https://claude.ai");
#endif
    // Reset's visible behavior is wired in overlay::UniversalReset (Linux parity).
}
void ResizeContent(const RECT& rect) {
#ifdef CRONQ_WEBVIEW2
    RECT client{};
    GetClientRect(g_parent, &client);
    g.slot = {std::clamp(rect.left, 0L, client.right), std::clamp(rect.top, 0L, client.bottom),
              std::clamp(rect.right, 0L, client.right), std::clamp(rect.bottom, 0L, client.bottom)};
    g.slot.right = std::max(g.slot.left, g.slot.right);
    g.slot.bottom = std::max(g.slot.top, g.slot.bottom);
    g.slotValid = g.slot.right > g.slot.left && g.slot.bottom > g.slot.top;
    UpdateLayout();
#else
    (void)rect;
#endif
}
void ResizeHost() {
#ifdef CRONQ_WEBVIEW2
    if (g_shuttingDown) return;
    UpdateLayout();
    for (auto& v : g.views)
        if (v.controller)
            Check(v.controller->NotifyParentWindowPositionChanged(), "NotifyParentWindowPositionChanged");
#endif
}
bool HasPopup() {
#ifdef CRONQ_WEBVIEW2
    return !g_shuttingDown && (g.popup || g.views[kPopup].core);
#else
    return false;
#endif
}
void ClosePopup() {
#ifdef CRONQ_WEBVIEW2
    if (g.popup) {
        g.popup->Complete();
        g.popup.reset();
    }
    CloseView(kPopup);
    g.slotValid = false;
    UpdateLayout();
    ui::PushState();
#endif
}
bool PostUiMessage(const std::string& message) {
#ifdef CRONQ_WEBVIEW2
    return !g_shuttingDown && g.views[kUi].core &&
           Check(g.views[kUi].core->PostWebMessageAsJson(Widen(message).c_str()), "PostWebMessageAsJson");
#else
    (void)message;
    return false;
#endif
}

#ifdef CRONQ_WEBVIEW2
bool g_urlInputFocused = false;

ICoreWebView2* GetCurrentKeyTarget() {
    if (HasPopup() && g.views[kPopup].core) return g.views[kPopup].core.Get();
    if (g_app == "chatgpt" && g.views[kChat].core) return g.views[kChat].core.Get();
    if (g_app == "claude" && g.views[kClaude].core) return g.views[kClaude].core.Get();
    if (g_app == "gemini" && g.views[kGemini].core) return g.views[kGemini].core.Get();
    if (g_app == "browser") {
        if (g_urlInputFocused && g.views[kUi].core) return g.views[kUi].core.Get();
        if (g.views[kBrowser].core) return g.views[kBrowser].core.Get();
    }
    if (g.views[kUi].core) return g.views[kUi].core.Get();
    return nullptr;
}
#endif

void NotifyPointerClick() {
#ifdef CRONQ_WEBVIEW2
    POINT cursor{};
    if (g_app == "browser" && GetCursorPos(&cursor) && ScreenToClient(g_parent, &cursor) &&
        PtInRect(&g.slot, cursor))
        g_urlInputFocused = false;
#endif
}

void SetUrlInputFocused(bool focused) {
#ifdef CRONQ_WEBVIEW2
    g_urlInputFocused = focused;
#else
    (void)focused;
#endif
}

void DispatchKeyEvent(WPARAM vk, LPARAM lParam) {
#ifdef CRONQ_WEBVIEW2
    if (g_shuttingDown) return;
    ICoreWebView2* target = GetCurrentKeyTarget();
    if (!target) return;

    bool isDown = (lParam & 1) != 0;
    bool autoRepeat = (lParam & (1 << 25)) != 0;
    int scanCode = static_cast<int>((lParam >> 16) & 0xFF);

    key_translate::KeyInfo ki = key_translate::TranslateVk(static_cast<int>(vk), (lParam & (8 << 1)) != 0);
    if (ki.isModifier) return;

    int modifiers = static_cast<int>((lParam >> 1) & 15);

    std::string typeStr = isDown ? "keyDown" : "keyUp";
    std::string keyStr = ki.key;
    std::string codeStr = ki.code;
    std::string textStr;
    std::string unmodTextStr;

    if (isDown) {
        BYTE keyState[256]{};
        if (modifiers & 1) keyState[VK_MENU] = keyState[VK_RMENU] = 0x80;
        if (modifiers & 2) keyState[VK_CONTROL] = keyState[VK_LCONTROL] = 0x80;
        if (modifiers & 8) keyState[VK_SHIFT] = keyState[VK_LSHIFT] = 0x80;
        keyState[VK_CAPITAL] = (lParam & (1 << 6)) ? 1 : 0;
        keyState[VK_NUMLOCK] = (lParam & (1 << 7)) ? 1 : 0;
        if (vk < 256) keyState[vk] |= 0x80;
        WCHAR buf[16] = {0};
        HKL hkl = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), nullptr));
        int res = ToUnicodeEx(static_cast<UINT>(vk), static_cast<UINT>(scanCode), keyState, buf, 8, 0x4, hkl);

        if (ki.printable && res > 0 && (!(modifiers & 3) || (modifiers & 3) == 3)) {
            std::string utf8 = Narrow(std::wstring(buf, res));
            keyStr = utf8;
            textStr = utf8;
            unmodTextStr = utf8;
            typeStr = "keyDown";
        } else {
            typeStr = "rawKeyDown";
            if (vk == VK_RETURN) {
                textStr = "\r";
                unmodTextStr = "\r";
            }
        }
    }

    std::ostringstream ss;
    ss << "{\"type\":\"" << typeStr << "\","
       << "\"key\":\"" << json::Escape(keyStr) << "\","
       << "\"code\":\"" << json::Escape(codeStr) << "\","
       << "\"windowsVirtualKeyCode\":" << static_cast<int>(vk) << ","
       << "\"modifiers\":" << modifiers;
    if (!textStr.empty()) {
        ss << ",\"text\":\"" << json::Escape(textStr) << "\""
           << ",\"unmodifiedText\":\"" << json::Escape(unmodTextStr) << "\"";
    }
    if (autoRepeat) {
        ss << ",\"autoRepeat\":true";
    }
    ss << "}";

    std::wstring params = Widen(ss.str());
    auto handler = MakeHandler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler, HRESULT, PCWSTR>(
        [](HRESULT hr, PCWSTR) -> HRESULT {
            Check(hr, "CDP input completion");
            return S_OK;
        });
    Check(target->CallDevToolsProtocolMethod(L"Input.dispatchKeyEvent", params.c_str(), handler.Get()),
          "Input.dispatchKeyEvent");
#else
    (void)vk;
    (void)lParam;
#endif
}

void DispatchClipboardAction(WPARAM vk, LPARAM lParam) {
#ifdef CRONQ_WEBVIEW2
    if (g_shuttingDown) return;
    ICoreWebView2* target = GetCurrentKeyTarget();
    if (!target) return;

    bool isDown = (lParam & 1) != 0;
    key_translate::KeyInfo ki = key_translate::TranslateVk(static_cast<int>(vk));

    if (!isDown) {
        std::string json = "{\"type\":\"keyUp\",\"key\":\"" + json::Escape(ki.key) + "\",\"code\":\"" +
                           json::Escape(ki.code) +
                           "\",\"windowsVirtualKeyCode\":" + std::to_string(static_cast<int>(vk)) +
                           ",\"modifiers\":2}";
        auto handler = MakeHandler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler, HRESULT, PCWSTR>(
            [](HRESULT hr, PCWSTR) -> HRESULT {
                Check(hr, "CDP input completion");
                return S_OK;
            });
        Check(
            target->CallDevToolsProtocolMethod(L"Input.dispatchKeyEvent", Widen(json).c_str(), handler.Get()),
            "clipboard dispatch");
        return;
    }

    if (vk == 'V') {
        PasteImageOrText();
        return;
    }

    std::string cmd;
    if (vk == 'A')
        cmd = "selectAll";
    else if (vk == 'C')
        cmd = "copy";
    else if (vk == 'X')
        cmd = "cut";
    else
        return;

    std::string json = "{\"type\":\"rawKeyDown\",\"key\":\"" + json::Escape(ki.key) + "\",\"code\":\"" +
                       json::Escape(ki.code) +
                       "\",\"windowsVirtualKeyCode\":" + std::to_string(static_cast<int>(vk)) +
                       ",\"modifiers\":2,\"commands\":[\"" + cmd + "\"]}";
    auto handler = MakeHandler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler, HRESULT, PCWSTR>(
        [](HRESULT hr, PCWSTR) -> HRESULT {
            Check(hr, "CDP input completion");
            return S_OK;
        });
    Check(target->CallDevToolsProtocolMethod(L"Input.dispatchKeyEvent", Widen(json).c_str(), handler.Get()),
          "clipboard dispatch");
#else
    (void)vk;
    (void)lParam;
#endif
}

void PasteImageOrText() {
#ifdef CRONQ_WEBVIEW2
    if (g_shuttingDown) return;
    ICoreWebView2* target = GetCurrentKeyTarget();
    if (!target) return;

    std::string b64Png;
    UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    bool hasImage = IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(CF_DIBV5) ||
                    (pngFmt && IsClipboardFormatAvailable(pngFmt));

    if (OpenClipboard(overlay::Hwnd())) {
        if (pngFmt && IsClipboardFormatAvailable(pngFmt)) {
            HANDLE hData = GetClipboardData(pngFmt);
            if (hData) {
                size_t size = GlobalSize(hData);
                const uint8_t* p = reinterpret_cast<const uint8_t*>(GlobalLock(hData));
                if (p) {
                    if (size > 0 && size <= image_logic::kMaxImageBytes) {
                        b64Png = snap_logic::Base64Encode(p, size);
                    }
                    GlobalUnlock(hData);
                }
            }
        } else {
            UINT format = IsClipboardFormatAvailable(CF_DIBV5) ? CF_DIBV5 : CF_DIB;
            HANDLE data = GetClipboardData(format);
            if (data) {
                const size_t size = GlobalSize(data);
                const auto* bytes = static_cast<const uint8_t*>(GlobalLock(data));
                if (bytes) {
                    int width = 0, height = 0;
                    std::vector<uint8_t> pixels, png;
                    if (image_logic::DecodeDib(bytes, size, &width, &height, &pixels) &&
                        image_codec::EncodePng(width, height, pixels.data(), &png))
                        b64Png = snap_logic::Base64Encode(png.data(), png.size());
                    else
                        LogErr("BROWSER", "Unsupported or invalid clipboard bitmap");
                    GlobalUnlock(data);
                }
            }
        }
        CloseClipboard();
    }

    // An image that could not be read is reported, never replaced by an older screenshot from disk.
    if (hasImage && b64Png.empty()) {
        LogErr("BROWSER", "Clipboard image could not be read; nothing pasted");
        overlay::ShowToast("Could not read the copied image");
        return;
    }

    if (!b64Png.empty()) {
        Log("BROWSER", "Injecting synthetic image paste event (b64 length=%zu)", b64Png.size());
        std::string js =
            "(function() {\n"
            "  try {\n"
            "    var b64 = \"" +
            b64Png +
            "\";\n"
            "    var byteChars = atob(b64);\n"
            "    var byteNums = new Array(byteChars.length);\n"
            "    for (var i = 0; i < byteChars.length; i++) {\n"
            "      byteNums[i] = byteChars.charCodeAt(i);\n"
            "    }\n"
            "    var byteArray = new Uint8Array(byteNums);\n"
            "    var blob = new Blob([byteArray], { type: 'image/png' });\n"
            "    var file = new File([blob], 'screenshot.png', { type: 'image/png', lastModified: Date.now() "
            "});\n"
            "    var dt = new DataTransfer();\n"
            "    dt.items.add(file);\n"
            "    var target = document.activeElement || document.body;\n"
            "    var pasteEvent = new ClipboardEvent('paste', {\n"
            "      clipboardData: dt,\n"
            "      bubbles: true,\n"
            "      cancelable: true\n"
            "    });\n"
            "    target.dispatchEvent(pasteEvent);\n"
            "  } catch(e) {\n"
            "    console.error('cronq image paste error:', e);\n"
            "  }\n"
            "})();";
        auto handler = MakeHandler<ICoreWebView2ExecuteScriptCompletedHandler, HRESULT, LPCWSTR>(
            [](HRESULT hr, LPCWSTR) -> HRESULT {
                Check(hr, "image paste completion");
                return S_OK;
            });
        Check(target->ExecuteScript(Widen(js).c_str(), handler.Get()), "image paste ExecuteScript");
    } else {
        std::string json =
            "{\"type\":\"rawKeyDown\",\"key\":\"v\",\"code\":\"KeyV\","
            "\"windowsVirtualKeyCode\":86,\"modifiers\":2,\"commands\":[\"paste\"]}";
        auto handler = MakeHandler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler, HRESULT, PCWSTR>(
            [](HRESULT hr, PCWSTR) -> HRESULT {
                Check(hr, "CDP input completion");
                return S_OK;
            });
        Check(
            target->CallDevToolsProtocolMethod(L"Input.dispatchKeyEvent", Widen(json).c_str(), handler.Get()),
            "clipboard dispatch");
    }
#endif
}
void SetCompositionHosting(bool enabled) {
    g_compositionRequested = enabled;
#ifdef CRONQ_WEBVIEW2
    g.compositionHosting = enabled;
#endif
}

bool IsCompositionHosting() { return g_compositionRequested; }
void SetSecondary(bool secondary) { g_secondaryRequested = secondary; }

void SetCompositionOpacity(float alpha) {
#ifdef CRONQ_WEBVIEW2
    if (!g.compositionHosting || !g.dcompDevice) return;
    if (!g.dcompOpacity) g.dcompDevice->CreateEffectGroup(g.dcompOpacity.ReleaseAndGetAddressOf());
    if (g.dcompOpacity) {
        float a = alpha < 0.1f ? 0.1f : (alpha > 1.0f ? 1.0f : alpha);
        g.dcompOpacity->SetOpacity(a);
        for (int i = 0; i < 6; ++i) {
            if (g.views[i].dcompRoot) g.views[i].dcompRoot->SetEffect(g.dcompOpacity.Get());
            else if (g.views[i].dcompVisual) g.views[i].dcompVisual->SetEffect(g.dcompOpacity.Get());
            if (g.views[i].host) InvalidateRect(g.views[i].host, nullptr, TRUE);
        }
        g.dcompDevice->Commit();
    }
#else
    (void)alpha;
#endif
}

void CommitComposition() {
#ifdef CRONQ_WEBVIEW2
    if (g.compositionHosting && g.dcompDevice) g.dcompDevice->Commit();
#endif
}

bool ForwardWheelMessage(UINT msg, WPARAM wp, LPARAM lp) {
#ifdef CRONQ_WEBVIEW2
    if (!g.compositionHosting || g_shuttingDown || !g_parent) return false;
    if (msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL) return false;
    POINT screenPt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    POINT clientPt = screenPt;
    ScreenToClient(g_parent, &clientPt);
    View* target = nullptr;
    if (HasPopup() && g.views[kPopup].compController) {
        target = &g.views[kPopup];
    } else if (g.slotValid && PtInRect(&g.slot, clientPt) && Active().compController) {
        target = &Active();
    } else if (g.views[kUi].compController) {
        target = &g.views[kUi];
    }
    if (!target || !target->host) return false;
    POINT hostPt = screenPt;
    ScreenToClient(target->host, &hostPt);
    const auto kind = msg == WM_MOUSEWHEEL ? COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL
                                           : COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL;
    const UINT32 delta = static_cast<UINT32>(static_cast<INT32>(GET_WHEEL_DELTA_WPARAM(wp)));
    return SUCCEEDED(target->compController->SendMouseInput(
        kind, MouseVirtualKeys(GET_KEYSTATE_WPARAM(wp)), delta, hostPt));
#else
    (void)msg;
    (void)wp;
    (void)lp;
    return false;
#endif
}

void SetGhost(bool ghost) {
#ifdef CRONQ_WEBVIEW2
    g.ghost = ghost;
    UpdateLayout();
#else
    (void)ghost;
#endif
}
}  // namespace browser
}  // namespace cronq
