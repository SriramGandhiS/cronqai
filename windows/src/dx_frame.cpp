#include "dx_frame.h"

#include <algorithm>
#include <cstring>

namespace dx_frame {

namespace {

HANDLE g_map = nullptr;
SharedDxFrame* g_view = nullptr;
HANDLE g_hookActive = nullptr;
HDC g_memDc = nullptr;
HBITMAP g_bmp = nullptr;
void* g_bits = nullptr;
int g_bmpW = 0;
int g_bmpH = 0;

void FreeDib() {
    if (g_bmp) { DeleteObject(g_bmp); g_bmp = nullptr; }
    if (g_memDc) { DeleteDC(g_memDc); g_memDc = nullptr; }
    g_bits = nullptr;
    g_bmpW = g_bmpH = 0;
}

bool EnsureDib(int w, int h) {
    if (g_bmp && g_bmpW == w && g_bmpH == h) return true;
    FreeDib();
    g_memDc = CreateCompatibleDC(nullptr);
    if (!g_memDc) return false;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    g_bmp = CreateDIBSection(g_memDc, &bmi, DIB_RGB_COLORS, &g_bits, nullptr, 0);
    if (!g_bmp || !g_bits) {
        FreeDib();
        return false;
    }
    SelectObject(g_memDc, g_bmp);
    g_bmpW = w;
    g_bmpH = h;
    return true;
}

}  // namespace

bool InitProducer() {
    if (g_view) return true;
    SECURITY_DESCRIPTOR sd{};
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    SECURITY_ATTRIBUTES sa{sizeof(sa), &sd, FALSE};

    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(SharedDxFrame),
                               L"Local\\CronqDxFrame");
    if (!g_map) return false;
    g_view = static_cast<SharedDxFrame*>(MapViewOfFile(g_map, FILE_MAP_WRITE, 0, 0, sizeof(SharedDxFrame)));
    if (!g_view) {
        CloseHandle(g_map);
        g_map = nullptr;
        return false;
    }
    std::memset(g_view, 0, sizeof(SharedDxFrame) - sizeof(g_view->bgra));
    g_view->magic = kMagic;
    return true;
}

void ShutdownProducer() {
    if (g_view) {
        g_view->visible = 0;
        InterlockedIncrement(&g_view->seq);
        UnmapViewOfFile(g_view);
        g_view = nullptr;
    }
    if (g_map) {
        CloseHandle(g_map);
        g_map = nullptr;
    }
    if (g_hookActive) {
        CloseHandle(g_hookActive);
        g_hookActive = nullptr;
    }
    FreeDib();
}

bool HasActiveHook() {
    HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\CronqDxHookActive");
    if (!ev) return false;
    CloseHandle(ev);
    return true;
}

void PublishWindow(HWND hwnd, int x, int y, int w, int h, bool visible) {
    if (!g_view && !InitProducer()) return;
    if (!visible || !hwnd || w <= 0 || h <= 0) {
        if (g_view->visible != 0) {
            g_view->visible = 0;
            InterlockedIncrement(&g_view->seq);
        }
        return;
    }
    if (!HasActiveHook()) return;

    const int cw = std::min(w, static_cast<int>(kMaxW));
    const int ch = std::min(h, static_cast<int>(kMaxH));
    if (!EnsureDib(cw, ch)) return;

    if (!PrintWindow(hwnd, g_memDc, PW_RENDERFULLCONTENT)) return;

    g_view->x = x;
    g_view->y = y;
    g_view->width = static_cast<uint32_t>(cw);
    g_view->height = static_cast<uint32_t>(ch);
    std::memcpy(g_view->bgra, g_bits, static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4);
    g_view->visible = 1;
    InterlockedIncrement(&g_view->seq);
}

}  // namespace dx_frame
