#include "platform/bundle_paths.hpp"

#include "platform/os.hpp"

namespace etvr::paths {

const fs::path& source_root() {
    static const fs::path root = [] {
        const fs::path resources = resource_dir().lexically_normal();
        std::error_code ec;
        const bool source = resources.filename() == "eyetrackapp" && fs::exists(resources.parent_path() / "app/CMakeLists.txt", ec);
        return source ? resources.parent_path() : fs::path();
    }();
    return root;
}

fs::path overlay_dir() {
    if (source_root().empty()) return resource(os::kIsLinux ? "tools/linux" : "tools");
    return source_root() / "overlay" / (os::kIsWindows ? "windows" : os::is_arm64() ? "linux-arm64" : "linux");
}

}  // namespace etvr::paths
