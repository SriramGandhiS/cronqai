#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace cronq {
namespace obf {

template <size_t N, uint8_t K>
struct XorStr {
    char data[N]{};
    constexpr explicit XorStr(const char (&s)[N]) {
        for (size_t i = 0; i < N; ++i) {
            uint8_t rk = static_cast<uint8_t>(K + static_cast<uint8_t>(i * 0x5Du) + 0xA7u);
            data[i] = static_cast<char>(static_cast<uint8_t>(s[i]) ^ rk);
        }
    }
    __declspec(noinline) std::string decode() const {
        std::string out(N - 1, '\0');
        for (size_t i = 0; i < N - 1; ++i) {
            volatile uint8_t rk = static_cast<uint8_t>(K + static_cast<uint8_t>(i * 0x5Du) + 0xA7u);
            volatile uint8_t b = static_cast<uint8_t>(data[i]);
            out[i] = static_cast<char>(b ^ rk);
        }
        return out;
    }
};

template <size_t N, uint16_t K>
struct XorWStr {
    wchar_t data[N]{};
    constexpr explicit XorWStr(const wchar_t (&s)[N]) {
        for (size_t i = 0; i < N; ++i) {
            uint16_t rk = static_cast<uint16_t>(K + static_cast<uint16_t>(i * 0x05D3u) + 0x3A71u);
            data[i] = static_cast<wchar_t>(static_cast<uint16_t>(s[i]) ^ rk);
        }
    }
    __declspec(noinline) std::wstring decode() const {
        std::wstring out(N - 1, L'\0');
        for (size_t i = 0; i < N - 1; ++i) {
            volatile uint16_t rk = static_cast<uint16_t>(K + static_cast<uint16_t>(i * 0x05D3u) + 0x3A71u);
            volatile uint16_t b = static_cast<uint16_t>(data[i]);
            out[i] = static_cast<wchar_t>(b ^ rk);
        }
        return out;
    }
};

}  // namespace obf
}  // namespace cronq

#define OBF_STR(lit) ([]() -> std::string { \
    constexpr ::cronq::obf::XorStr<sizeof(lit), static_cast<uint8_t>((__LINE__ * 37u + 0x4Du) & 0xFFu)> _s(lit); \
    return _s.decode(); \
}())

#define OBF_WSTR(lit) ([]() -> std::wstring { \
    constexpr ::cronq::obf::XorWStr<sizeof(lit) / sizeof(wchar_t), static_cast<uint16_t>((__LINE__ * 257u + 0x1B4Du) & 0xFFFFu)> _s(lit); \
    return _s.decode(); \
}())
