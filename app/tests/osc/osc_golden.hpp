// The Python app's own output (tests/golden/osc_core.py)
#pragma once
#include <fstream>
#include <string>
#include <string_view>

#include "core/config.hpp"

namespace etvr::osc_test {

inline const Json& golden() {
    static const Json data = Json::parse(std::ifstream(ETVR_FIXTURES "/osc/osc_core.json"));
    return data;
}

inline std::string base64_decode(std::string_view text) {
    constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    uint32_t bits = 0;
    int count = 0;
    for (const char c : text) {
        const size_t value = kAlphabet.find(c);
        if (value == std::string_view::npos) break;  // "="
        bits = bits << 6 | static_cast<uint32_t>(value);
        if ((count += 6) >= 8) out.push_back(static_cast<char>(bits >> (count -= 8)));
    }
    return out;
}

}  // namespace etvr::osc_test
