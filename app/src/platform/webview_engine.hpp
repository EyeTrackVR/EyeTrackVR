// The browser for the contribution check on Linux systems without WebKitGTK, such as a Steam Frame title's runtime: Electron, in a
// pinned version from its own release page. It is 125 MB, so it is downloaded the first time a check needs it
#pragma once
#include <optional>
#include <string_view>

#include "platform/pinned_download.hpp"

namespace etvr::webview {

// For machine as os::machine() names it. nullopt when there is no build for it
std::optional<pinned::Release> engine_release(std::string_view machine);

paths::fs::path engine_home();

}  // namespace etvr::webview
