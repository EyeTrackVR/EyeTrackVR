// One EyeTrackVR per user: a second copy would fight the first over cameras and OSC ports (utils/single_instance.py)
#pragma once
#include <filesystem>

namespace etvr::single_instance {

// %LOCALAPPDATA%, ~/Library/Application Support or $XDG_RUNTIME_DIR, $XDG_STATE_HOME, ~/.local/state, then
// EyeTrackVR/eyetrackapp.lock
std::filesystem::path lock_path();
// True when this process is the only running EyeTrackVR; it stays so until release() or exit. Also true when the lock file
// can't be made: never refuse to start because of it. Doesn't block
bool acquire(const std::filesystem::path& path = lock_path());
void release();

}  // namespace etvr::single_instance
