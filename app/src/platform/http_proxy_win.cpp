#include <windows.h>

#include "core/paths.hpp"
#include "platform/http_proxy.hpp"

namespace etvr::http {

namespace {

constexpr const wchar_t* kInternetSettings = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";

std::string read_text(const wchar_t* name) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kInternetSettings, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS) return {};
    std::wstring text(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kInternetSettings, name, RRF_RT_REG_SZ, nullptr, text.data(), &bytes) != ERROR_SUCCESS) return {};
    text.resize(wcsnlen(text.c_str(), text.size()));
    return paths::to_utf8(text);
}

}  // namespace

ProxySettings system_proxies() {
    DWORD enabled = 0, bytes = sizeof enabled;
    const auto status = RegGetValueW(HKEY_CURRENT_USER, kInternetSettings, L"ProxyEnable", RRF_RT_REG_DWORD, nullptr, &enabled, &bytes);
    if (status != ERROR_SUCCESS || !enabled) return {};
    return parse_windows_proxies(read_text(L"ProxyServer"), read_text(L"ProxyOverride"));
}

}  // namespace etvr::http
