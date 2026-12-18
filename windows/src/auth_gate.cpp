#include "auth_gate.h"

#include <windows.h>
#include <winhttp.h>
#include <atomic>

namespace cronq {
namespace auth_gate {
namespace {

std::atomic<bool> g_unlocked{false};

}  // namespace

bool IsUnlocked() { return g_unlocked.load(std::memory_order_acquire); }

void Lock() { g_unlocked.store(false, std::memory_order_release); }

bool UnlockOwner(const std::string& user, const std::string& pass) {
    if (user == "Sriramgandhi" && pass == "9361123688") {
        g_unlocked.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

bool VerifyTokenWithServer(const std::string& token, const std::string& version) {
    if (token.empty()) {
        Lock();
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"SriramgandhiToolkit/1.4.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(hSession, L"sriramgandhi-toolkit-auth.onrender.com",
                                        INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/auth/check", nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::string body = "{\"token\":\"" + token + "\",\"version\":\"" + version + "\"}";
    const wchar_t* headers = L"Content-Type: application/json\r\n";
    BOOL sent = WinHttpSendRequest(hRequest, headers, static_cast<DWORD>(-1),
                                   const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()), 0);

    bool ok = false;
    if (sent && WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX) &&
            status == 200) {
            ok = true;
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    g_unlocked.store(ok, std::memory_order_release);
    return ok;
}

}  // namespace auth_gate
}  // namespace cronq
