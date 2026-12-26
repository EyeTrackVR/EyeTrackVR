// The scheme://left and scheme://right capture sources. No allocation: asked for every frame
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "core/ascii.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr::source_address {

inline std::string http_url(std::string_view address) {
    std::string url(ascii::trimmed(address));
    for (size_t at = url.find(' '); at != std::string::npos; at = url.find(' ', at + 3)) url.replace(at, 1, "%20");
    return url;
}

// What follows the scheme ("frame://"), or nullopt for another source
inline std::optional<std::string_view> after_scheme(const CaptureSource& source, std::string_view scheme) {
    const auto* address = std::get_if<std::string>(&source);
    if (!address) return std::nullopt;
    const std::string_view text = ascii::trimmed(*address);
    if (!ascii::equals(text.substr(0, scheme.size()), scheme)) return std::nullopt;
    return text.substr(scheme.size());
}

inline std::optional<EyeId> side(const CaptureSource& source, std::string_view scheme) {
    auto rest = after_scheme(source, scheme);
    if (!rest) return std::nullopt;
    while (!rest->empty() && rest->front() == '/') rest->remove_prefix(1);
    while (!rest->empty() && rest->back() == '/') rest->remove_suffix(1);
    if (ascii::equals(*rest, "left")) return EyeId::Left;
    if (ascii::equals(*rest, "right")) return EyeId::Right;
    return std::nullopt;
}

}  // namespace etvr::source_address
