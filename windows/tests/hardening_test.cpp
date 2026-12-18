#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>

#include <cassert>
#include <cstdio>
#include <string>

#include "../src/dx_frame.h"

#pragma comment(lib, "advapi32.lib")

namespace {

std::wstring SelfDir() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    assert(n > 0 && n < 32768);
    std::wstring s(buf, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : s.substr(0, slash);
}

void TestDxFrameAndHookDll() {
    assert(dx_frame::InitProducer());

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CronqHardeningTestWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, L"CronqHardeningTestWnd", L"", WS_POPUP, 0, 0, 120, 80, nullptr, nullptr,
                                wc.hInstance, nullptr);
    assert(hwnd != nullptr);

    std::wstring dllPath = SelfDir() + L"\\cronq_dx_hook.dll";
    HMODULE hookMod = LoadLibraryW(dllPath.c_str());
    assert(hookMod != nullptr);

    // Wait up to 2s for InitThread inside cronq_dx_hook.dll to signal CronqDxHookActive.
    bool active = false;
    for (int i = 0; i < 40; ++i) {
        if (dx_frame::HasActiveHook()) {
            active = true;
            break;
        }
        Sleep(50);
    }
    assert(active);

    // Publish a frame while hook is active and verify shared memory state.
    dx_frame::PublishWindow(hwnd, 10, 20, 120, 80, true);
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\CronqDxFrame");
    assert(map != nullptr);
    const auto* view = static_cast<const dx_frame::SharedDxFrame*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
    assert(view != nullptr);
    assert(view->magic == dx_frame::kMagic);
    assert(view->visible == 1);
    assert(view->width == 120 && view->height == 80);
    assert(view->x == 10 && view->y == 20);
    UnmapViewOfFile(view);
    CloseHandle(map);

    assert(FreeLibrary(hookMod));
    dx_frame::ShutdownProducer();
    DestroyWindow(hwnd);
    UnregisterClassW(L"CronqHardeningTestWnd", wc.hInstance);
    std::printf("PASS: TestDxFrameAndHookDll\n");
}

void TestDaclHardening() {
    SID_IDENTIFIER_AUTHORITY worldAuth = SECURITY_WORLD_SID_AUTHORITY;
    PSID everyone = nullptr;
    assert(AllocateAndInitializeSid(&worldAuth, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &everyone));
    PACL oldDacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    assert(GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                           &oldDacl, nullptr, &sd) == ERROR_SUCCESS);
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME;
    ea.grfAccessMode = DENY_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = static_cast<LPWSTR>(everyone);
    PACL newDacl = nullptr;
    assert(SetEntriesInAclW(1, &ea, oldDacl, &newDacl) == ERROR_SUCCESS && newDacl != nullptr);
    assert(SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                           newDacl, nullptr) == ERROR_SUCCESS);
    LocalFree(newDacl);
    if (sd) LocalFree(sd);
    FreeSid(everyone);

    // PROCESS_TERMINATE must be denied, while SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION must succeed.
    HANDLE hKill = OpenProcess(PROCESS_TERMINATE, FALSE, GetCurrentProcessId());
    assert(hKill == nullptr && GetLastError() == ERROR_ACCESS_DENIED);

    HANDLE hWatch = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    assert(hWatch != nullptr);
    CloseHandle(hWatch);
    std::printf("PASS: TestDaclHardening\n");
}

}  // namespace

int main() {
    TestDxFrameAndHookDll();
    TestDaclHardening();
    return 0;
}
