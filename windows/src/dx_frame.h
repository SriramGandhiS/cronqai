#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>

namespace dx_frame {

constexpr uint32_t kMagic = 0x43524E51;  // 'CRNQ'
constexpr uint32_t kMaxW = 1920;
constexpr uint32_t kMaxH = 1080;

#pragma pack(push, 1)
struct SharedDxFrame {
    uint32_t magic;
    volatile LONG seq;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t visible;
    uint8_t bgra[kMaxW * kMaxH * 4];
};
#pragma pack(pop)

// Producer API (used by cronqw.exe)
bool InitProducer();
void ShutdownProducer();
bool HasActiveHook();
void PublishWindow(HWND hwnd, int x, int y, int w, int h, bool visible);

}  // namespace dx_frame
