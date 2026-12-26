#include "platform/webview_engine.hpp"

#include <fmt/format.h>

namespace etvr::webview {
namespace {

// To update: take a supported release from https://releases.electronjs.org and both hashes from its SHASUMS256.txt
constexpr const char* kVersion = "45.8.2";

}  // namespace

std::optional<pinned::Release> engine_release(std::string_view machine) {
    const auto build = [](const std::string& cpu, const char* sha256, uint64_t size) {
        const std::string name = fmt::format("electron-v{}-linux-{}", kVersion, cpu);
        return pinned::Release{name, fmt::format("https://github.com/electron/electron/releases/download/v{}/{}.zip", kVersion, name), sha256,
                             size, "electron"};
    };
    if (machine == "aarch64") return build("arm64", "95495383472fad0dd0ad369db46ec53b59ec74b47ce44efc3f67011b8b31eecc", 125209705);
    if (machine == "x86_64") return build("x64", "fac4e412c83c71d4fe78c098aba46486db84e76e7511bce28dfe914ee2c737a3", 124257934);
    return std::nullopt;
}

paths::fs::path engine_home() { return pinned::data_home() / "webview"; }

}  // namespace etvr::webview
