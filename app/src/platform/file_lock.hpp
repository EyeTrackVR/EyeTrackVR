// A lock file between processes. The OS frees it when its holder exits, however it ends. Python releases of the app take the
// same locks: flock() on Linux and macOS, the file's first byte on Windows
#pragma once
#include <cstdint>
#include <filesystem>

namespace etvr {

class FileLock {
public:
    enum class Result {
        Locked,
        Busy,        // held by another process, or by another FileLock of this one
        Unavailable  // the file can't be opened or made
    };

    FileLock() = default;
    ~FileLock() { unlock(); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

    // Never blocks and makes missing folders. Locked again when this object already holds a lock
    Result try_lock(const std::filesystem::path& file);
    void unlock();  // leaves the file in place
    bool locked() const { return handle_ != -1; }

private:
    intptr_t handle_ = -1;  // a file descriptor, or a HANDLE on Windows
};

}  // namespace etvr
