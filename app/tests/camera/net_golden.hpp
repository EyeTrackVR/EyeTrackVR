// tests/golden/camera_net.py's output
#pragma once
#include <string>

#include "core/config.hpp"

inline const etvr::Json& golden() {
    static const auto data = etvr::Json::parse(etvr::paths::read_file(ETVR_FIXTURES "/camera/net.json"));
    return data;
}

inline std::string from_hex(const std::string& text) {
    std::string bytes;
    for (size_t i = 0; i + 1 < text.size(); i += 2) bytes += static_cast<char>(std::stoi(text.substr(i, 2), nullptr, 16));
    return bytes;
}
