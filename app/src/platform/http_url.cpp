#include <algorithm>

#include "platform/http.hpp"

namespace etvr::http {

namespace {

bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return out;
}

int hex_value(char c) {
    if (is_digit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// What precedes the separator; text keeps what follows it, or becomes empty
std::string_view take_until(std::string_view& text, char separator) {
    const size_t at = text.find(separator);
    const std::string_view head = text.substr(0, at);
    text = at == std::string_view::npos ? std::string_view{} : text.substr(at + 1);
    return head;
}

}  // namespace

std::optional<Url> split_url(std::string_view address) {
    while (!address.empty() && static_cast<unsigned char>(address.front()) <= ' ') address.remove_prefix(1);
    std::string cleaned(address);
    cleaned.erase(std::remove_if(cleaned.begin(), cleaned.end(), [](char c) { return c == '\t' || c == '\r' || c == '\n'; }),
                  cleaned.end());
    std::string_view rest = cleaned;

    Url url;
    const size_t colon = rest.find(':');
    if (colon != std::string_view::npos && colon > 0 && is_alpha(rest[0]) &&
        std::all_of(rest.begin(), rest.begin() + static_cast<std::ptrdiff_t>(colon),
                    [](char c) { return is_alpha(c) || is_digit(c) || c == '+' || c == '-' || c == '.'; })) {
        url.scheme = lower(rest.substr(0, colon));
        rest.remove_prefix(colon + 1);
    }
    if (rest.substr(0, 2) != "//") return std::nullopt;
    rest.remove_prefix(2);
    std::string_view authority = rest.substr(0, rest.find_first_of("/?#"));
    rest.remove_prefix(authority.size());

    std::string_view before_fragment = take_until(rest, '#');
    url.fragment = rest;
    url.path = take_until(before_fragment, '?');
    url.query = before_fragment;

    if (const size_t at = authority.rfind('@'); at != std::string_view::npos) {
        std::string_view credentials = authority.substr(0, at);
        authority.remove_prefix(at + 1);
        url.user = take_until(credentials, ':');
        url.password = credentials;
    }
    std::string_view port;
    if (!authority.empty() && authority.front() == '[') {
        const size_t end = authority.find(']');
        if (end == std::string_view::npos) return std::nullopt;
        const std::string_view host = authority.substr(1, end - 1);
        const std::string_view number = host.substr(0, host.find('%'));  // without the zone
        if (number.find(':') == std::string_view::npos ||
            !std::all_of(number.begin(), number.end(), [](char c) { return hex_value(c) >= 0 || c == ':' || c == '.'; }))
            return std::nullopt;
        // The zone of a link-local address is an adapter's name: its case counts
        url.host = lower(number) + std::string(host.substr(number.size()));
        port = authority.substr(end + 1);
        if (!port.empty() && port.front() != ':') return std::nullopt;
        if (!port.empty()) port.remove_prefix(1);
    } else {
        if (authority.find_first_of("[]") != std::string_view::npos) return std::nullopt;
        port = authority;
        url.host = lower(take_until(port, ':'));
    }
    if (url.host.empty()) return std::nullopt;
    if (!port.empty()) {
        int number = 0;
        for (const char c : port) {
            if (!is_digit(c)) return std::nullopt;
            number = number * 10 + (c - '0');
            if (number > 65535) return std::nullopt;
        }
        url.port = number;
    }
    return url;
}

std::string url_unquote(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%' && i + 2 < text.size() && hex_value(text[i + 1]) >= 0 && hex_value(text[i + 2]) >= 0) {
            out += static_cast<char>(hex_value(text[i + 1]) * 16 + hex_value(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

}  // namespace etvr::http
