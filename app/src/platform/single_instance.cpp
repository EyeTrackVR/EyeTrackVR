#include "platform/single_instance.hpp"

#include <mutex>

#include "core/paths.hpp"
#include "platform/file_lock.hpp"
#include "platform/os.hpp"

namespace etvr::single_instance {
namespace {

std::mutex mutex;
FileLock& lock() {
    static auto& held = *new FileLock;  // kept until the process is gone, also during exit
    return held;
}

}  // namespace

std::filesystem::path lock_path() {
    constexpr const char* kName = "eyetrackapp.lock";
    if (os::kIsWindows) return paths::windows_data_home() / kName;
    if (os::kIsMac) return paths::home_dir() / "Library/Application Support/EyeTrackVR" / kName;
    std::filesystem::path base = paths::home_dir() / ".local/state";
    for (const char* variable : {"XDG_STATE_HOME", "XDG_RUNTIME_DIR"}) {
        if (const std::string value = paths::env(variable); !value.empty()) base = paths::from_utf8(value);
    }
    return base / "EyeTrackVR" / kName;
}

bool acquire(const std::filesystem::path& path) {
    std::lock_guard guard(mutex);
    return lock().try_lock(path) != FileLock::Result::Busy;
}

void release() {
    std::lock_guard guard(mutex);
    lock().unlock();
}

}  // namespace etvr::single_instance
