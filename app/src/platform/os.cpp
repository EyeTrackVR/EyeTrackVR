#include "platform/os.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>

namespace etvr::os {

std::string_view platform_name() { return kIsWindows ? "win32" : kIsMac ? "darwin" : "linux"; }

bool is_arm64() {
    static const bool arm = [] {
        const std::string name = machine();
        return name == "ARM64" || name == "arm64" || name == "aarch64";
    }();
    return arm;
}

void trim_heap() {
#ifdef __APPLE__
    // macOS only takes back the oldest of the last large blocks freed, and malloc_zone_pressure_relief() leaves them alone.
    // So push them out with blocks that are never touched, and so never take up memory
    constexpr size_t kBlock = size_t{64} << 20;
    void* volatile blocks[128];
    for (void* volatile& block : blocks) block = std::malloc(kBlock);
    for (void* volatile& block : blocks) std::free(block);
#endif
}

bool lists_dsp_service(std::string_view proc_net_unix) {
    constexpr std::string_view kName = "@dsp_service";
    for (size_t start = 0; start < proc_net_unix.size();) {
        const size_t end = std::min(proc_net_unix.find('\n', start), proc_net_unix.size());
        std::string_view line = proc_net_unix.substr(start, end - start);
        line = line.substr(0, line.find_last_not_of(" \t\r\v\f") + 1);
        if (line.size() >= kName.size() && line.substr(line.size() - kName.size()) == kName) return true;
        start = end + 1;
    }
    return false;
}

bool is_steam_frame() {
    static const bool frame = [] {
        if (!kIsLinux || !is_arm64()) return false;
        std::ifstream sockets("/proc/net/unix");
        return lists_dsp_service(std::string(std::istreambuf_iterator<char>(sockets), {}));
    }();
    return frame;
}

}  // namespace etvr::os
