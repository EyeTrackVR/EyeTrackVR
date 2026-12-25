// The scheme://left and scheme://right capture sources. No allocation: asked for every frame
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr::source_address {

inline char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

inline std::string_view trimmed(std::string_view text) {
    constexpr std::string_view kSpace = " \t\n\r\f\v";
    const size_t begin = text.find_first_not_of(kSpace);
    return begin == std::string_view::npos ? std::string_view() : text.substr(begin, text.find_last_not_of(kSpace) - begin + 1);
}

// wanted is lower case already
inline bool equals(std::string_view text, std::string_view wanted) {
    if (text.size() != wanted.size()) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (lower(text[i]) != wanted[i]) return false;
    }
    return true;
}

// What follows the scheme ("frame://"), or nullopt for another source
inline std::optional<std::string_view> after_scheme(const CaptureSource& source, std::string_view scheme) {
    const auto* address = std::get_if<std::string>(&source);
    if (!address) return std::nullopt;
    const std::string_view text = trimmed(*address);
    if (!equals(text.substr(0, scheme.size()), scheme)) return std::nullopt;
    return text.substr(scheme.size());
}

inline std::optional<EyeId> side(const CaptureSource& source, std::string_view scheme) {
    auto rest = after_scheme(source, scheme);
    if (!rest) return std::nullopt;
    while (!rest->empty() && rest->front() == '/') rest->remove_prefix(1);
    while (!rest->empty() && rest->back() == '/') rest->remove_suffix(1);
    if (equals(*rest, "left")) return EyeId::Left;
    if (equals(*rest, "right")) return EyeId::Right;
    return std::nullopt;
}

}  // namespace etvr::source_address
