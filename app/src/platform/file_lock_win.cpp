#include "platform/win_util.hpp"

#include <utility>

#include "platform/file_lock.hpp"

namespace etvr {

FileLock::Result FileLock::try_lock(const std::filesystem::path& file) {
    if (locked()) return Result::Locked;
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return Result::Unavailable;
    LARGE_INTEGER size{};
    DWORD written = 0;
    if (GetFileSizeEx(handle, &size) && size.QuadPart == 0) WriteFile(handle, "0", 1, &written, nullptr);
    if (!LockFile(handle, 0, 0, 1, 0)) {
        CloseHandle(handle);
        return Result::Busy;
    }
    handle_ = reinterpret_cast<intptr_t>(handle);
    return Result::Locked;
}

void FileLock::unlock() {
    if (!locked()) return;
    HANDLE handle = reinterpret_cast<HANDLE>(std::exchange(handle_, -1));
    UnlockFile(handle, 0, 0, 1, 0);  // closing would free it too, but only some time later
    CloseHandle(handle);
}

}  // namespace etvr
