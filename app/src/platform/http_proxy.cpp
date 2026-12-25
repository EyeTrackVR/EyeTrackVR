#include "platform/http_proxy.hpp"

#include <algorithm>
#include <cstdint>

#include "core/paths.hpp"

namespace etvr::http {

namespace {

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return out;
}

std::string_view strip(std::string_view text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    while (!text.empty()) {
        const size_t end = std::min(text.find(separator), text.size());
        if (const auto part = strip(text.substr(0, end)); !part.empty()) parts.emplace_back(part);
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return parts;
}

bool ends_with(std::string_view text, std::string_view end) {
    return text.size() >= end.size() && text.substr(text.size() - end.size()) == end;
}

// * and ?, as fnmatch
bool matches(std::string_view text, std::string_view pattern) {
    size_t t = 0, p = 0, star = std::string_view::npos, resume = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            resume = t;
        } else if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            p++;
            t++;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') p++;
    return p == pattern.size();
}

std::optional<uint32_t> parse_ipv4(std::string_view text) {
    uint32_t address = 0;
    for (int part = 0; part < 4; part++) {
        const size_t end = part < 3 ? text.find('.') : text.size();
        if (end == std::string_view::npos || end == 0 || end > 3) return std::nullopt;
        uint32_t value = 0;
        for (const char c : text.substr(0, end)) {
            if (c < '0' || c > '9') return std::nullopt;
            value = value * 10 + static_cast<uint32_t>(c - '0');
        }
        if (value > 255) return std::nullopt;
        address = address << 8 | value;
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return address;
}

// "192.168.0.0/16". The system's settings also shorten it to "192.168/16" or "192.168"
bool in_range(uint32_t address, std::string_view range, bool short_forms) {
    const size_t slash = range.find('/');
    if (slash == std::string_view::npos && !short_forms) return false;
    std::string network(range.substr(0, slash));
    uint32_t bits = 32;
    if (short_forms) {
        for (auto dots = std::count(network.begin(), network.end(), '.'); dots < 3; dots++) {
            network += ".0";
            bits -= 8;
        }
    }
    const auto first = parse_ipv4(network);
    if (!first) return false;
    if (slash != std::string_view::npos) {
        const std::string_view digits = range.substr(slash + 1);
        if (digits.empty() || digits.size() > 2) return false;
        bits = 0;
        for (const char c : digits) {
            if (c < '0' || c > '9') return false;
            bits = bits * 10 + static_cast<uint32_t>(c - '0');
        }
    }
    if (bits < 1 || bits > 32) return false;
    const uint32_t mask = ~uint32_t{0} << (32 - bits);
    return (address & mask) == (*first & mask);
}

bool bypassed(const ProxySettings& settings, const Url& url) {
    const auto address = parse_ipv4(url.host);
    if (settings.bypass_simple_names && url.host.find('.') == std::string::npos) return true;
    const std::string with_port = url.port ? url.host + ":" + std::to_string(*url.port) : url.host;
    for (const std::string& entry : settings.bypass) {
        const std::string rule = lower(entry);
        if (address && in_range(*address, rule, !settings.from_environment)) return true;
        if (!settings.from_environment) {
            if (matches(url.host, rule)) return true;
            continue;
        }
        if (rule == "*" || ends_with(url.host, rule) || ends_with(with_port, rule)) return true;
        if (rule.front() == '.' && url.host == rule.substr(1)) return true;
    }
    return false;
}

std::string env_any_case(const char* name) {
    std::string value = paths::env(name);
    if (!value.empty()) return value;
    std::string upper(name);
    for (char& c : upper)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    return paths::env(upper.c_str());
}

}  // namespace

std::optional<ProxySettings> environment_proxies() {
    ProxySettings settings;
    settings.from_environment = true;
    const std::string all = env_any_case("all_proxy"), none = env_any_case("no_proxy");
    settings.http = env_any_case("http_proxy");
    settings.https = env_any_case("https_proxy");
    if (settings.http.empty() && settings.https.empty() && all.empty() && none.empty()) return std::nullopt;
    if (settings.http.empty()) settings.http = all;
    if (settings.https.empty()) settings.https = all;
    settings.bypass = split(none, ',');
    return settings;
}

std::string choose_proxy(const ProxySettings& settings, const Url& url) {
    const std::string& proxy = url.scheme == "https" ? settings.https : settings.http;
    return proxy.empty() || bypassed(settings, url) ? std::string() : proxy;
}

ProxySettings parse_windows_proxies(std::string_view server, std::string_view bypass) {
    ProxySettings settings;
    std::string socks;
    for (const std::string& part : split(server, ';')) {
        const size_t equals = part.find('=');
        const std::string kind = equals == std::string::npos ? "" : lower(strip(std::string_view(part).substr(0, equals)));
        std::string address(equals == std::string::npos ? std::string_view(part) : strip(std::string_view(part).substr(equals + 1)));
        const bool has_scheme = address.find("://") != std::string::npos;
        if (kind == "socks") {
            // Windows' SOCKS proxies speak version 4
            if (lower(address).rfind("socks://", 0) == 0) address = address.substr(8);
            socks = address.find("://") == std::string::npos ? "socks4://" + address : address;
            continue;
        }
        if (!has_scheme) address = "http://" + address;
        if (kind.empty() || kind == "http") settings.http = address;
        if (kind.empty() || kind == "https") settings.https = address;
    }
    if (settings.http.empty()) settings.http = socks;
    if (settings.https.empty()) settings.https = socks;
    for (std::string& entry : split(bypass, ';')) {
        if (entry == "<local>")
            settings.bypass_simple_names = true;
        else
            settings.bypass.push_back(std::move(entry));
    }
    return settings;
}

}  // namespace etvr::http
