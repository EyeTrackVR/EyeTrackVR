#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <utility>

#include "platform/file_lock.hpp"

namespace etvr {

FileLock::Result FileLock::try_lock(const std::filesystem::path& file) {
    if (locked()) return Result::Locked;
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const int fd = open(file.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0) return Result::Unavailable;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return Result::Busy;
    }
    handle_ = fd;
    return Result::Locked;
}

void FileLock::unlock() {
    if (locked()) close(static_cast<int>(std::exchange(handle_, -1)));
}

}  // namespace etvr
