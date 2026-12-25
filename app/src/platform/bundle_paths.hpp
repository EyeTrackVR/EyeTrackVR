// The native parts that come with the app, and where a build run from the repository finds them
#pragma once
#include "core/paths.hpp"

namespace etvr::paths {

// The repository's root (its eyetrackapp/ is the resource folder), or "" for a packaged app. Native parts are built into its
// build/ by hand and downloaded into its overlay/. Cached; any thread
const fs::path& source_root();
// The folder of the in-VR overlay program and the OpenVR library it brings: tools/ of the resources (Linux: tools/linux/), in a
// source tree overlay/windows, overlay/linux or overlay/linux-arm64. Need not exist
fs::path overlay_dir();

}  // namespace etvr::paths
