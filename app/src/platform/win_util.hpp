// Small helpers for the Windows files
#pragma once
#include <winsock2.h>
#include <windows.h>

#include <memory>
#include <string>
#include <string_view>
#include <system_error>

#include "core/paths.hpp"

namespace etvr::win {

// Broken characters become U+FFFD; the conversions of std::filesystem::path would throw
inline std::wstring wide(std::string_view text) {
    const int size = static_cast<int>(text.size());
    std::wstring out(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, text.data(), size, nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), size, out.data(), static_cast<int>(out.size()));
    return out;
}
inline std::string utf8(std::wstring_view text) {
    const int size = static_cast<int>(text.size());
    std::string out(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, text.data(), size, nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), size, out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

inline std::error_code error_code(DWORD code) { return {static_cast<int>(code), std::system_category()}; }
inline std::error_code last_error() { return error_code(GetLastError()); }

struct HandleCloser {
    using pointer = HANDLE;
    void operator()(HANDLE handle) const {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};
// Holds nullptr or a handle; INVALID_HANDLE_VALUE is turned into nullptr by own()
using Handle = std::unique_ptr<void, HandleCloser>;
inline Handle own(HANDLE handle) { return Handle(handle == INVALID_HANDLE_VALUE ? nullptr : handle); }

// For a wait function: rounded up, negative without limit
inline DWORD wait_ms(double seconds) {
    if (seconds < 0) return INFINITE;
    const double ms = seconds * 1000.0;
    return ms >= 4e9 ? static_cast<DWORD>(INFINITE - 1) : static_cast<DWORD>(ms) + (ms > static_cast<double>(static_cast<DWORD>(ms)) ? 1 : 0);
}

}  // namespace etvr::win
