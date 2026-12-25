#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

#include "platform/private_files.hpp"
#include "platform/private_files_detail.hpp"

namespace etvr::private_files {
namespace {

std::error_code last_error() { return {errno, std::generic_category()}; }

bool write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t count = write(fd, data.data(), data.size());
        if (count > 0) data.remove_prefix(static_cast<size_t>(count));
        if (count < 0 && errno != EINTR) return false;
    }
    return true;
}

}  // namespace

void restrict_access(const std::filesystem::path& path, bool directory) {
    if (chmod(path.c_str(), directory ? 0700 : 0600) != 0) {
        throw std::filesystem::filesystem_error("cannot restrict access", path, last_error());
    }
}

namespace detail {

void create_private_file(const std::filesystem::path& path, std::string_view data) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::filesystem::filesystem_error("cannot create", path, last_error());
    std::error_code error;
    if (fchmod(fd, 0600) != 0 || !write_all(fd, data) || fsync(fd) != 0) error = last_error();
    if (close(fd) != 0 && !error) error = last_error();
    if (!error) return;
    unlink(path.c_str());
    throw std::filesystem::filesystem_error("cannot write", path, error);
}

std::error_code create_private_directory(const std::filesystem::path& path) {
    return mkdir(path.c_str(), 0700) == 0 ? std::error_code() : last_error();
}

}  // namespace detail
}  // namespace etvr::private_files
