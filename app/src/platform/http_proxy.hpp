// Which proxy a request goes through, chosen like Python's requests and urllib do
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "platform/http.hpp"

namespace etvr::http {

struct ProxySettings {
    std::string http, https;           // the proxy for each kind of address, "" for none
    std::vector<std::string> bypass;   // hosts reached without it
    bool bypass_simple_names = false; // also every name without a dot
    bool from_environment = false;     // bypass holds name endings and IPv4 ranges (no_proxy), otherwise patterns with * and ?
};

// From http_proxy, https_proxy, all_proxy and no_proxy. nullopt when none is set: then the system's settings count
std::optional<ProxySettings> environment_proxies();
// Windows' Internet settings or macOS' network settings. Empty on Linux
ProxySettings system_proxies();
// The proxy to use, "" for a direct connection
std::string choose_proxy(const ProxySettings& settings, const Url& url);

// The parts of Windows' ProxyServer ("host:port" or "http=host:port;https=...") and ProxyOverride ("*.local;<local>") values
ProxySettings parse_windows_proxies(std::string_view server, std::string_view bypass);

}  // namespace etvr::http
