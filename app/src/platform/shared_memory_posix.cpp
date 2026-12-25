#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

#include "platform/shared_memory.hpp"

namespace etvr {
namespace {

// The mapping stays when the descriptor is closed. nullptr with the reason in error
uint8_t* map(int fd, size_t size, int protection, std::error_code& error) {
    void* data = mmap(nullptr, size, protection, MAP_SHARED, fd, 0);
    if (data != MAP_FAILED) return static_cast<uint8_t*>(data);
    error.assign(errno, std::generic_category());
    return nullptr;
}

}  // namespace

std::unique_ptr<SharedMemory> SharedMemory::create(const std::string& name, size_t size, std::error_code& error) {
    error.clear();
    const int fd = ::open(name.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    std::unique_ptr<SharedMemory> memory;
    if (fd < 0 || fchmod(fd, 0600) != 0 || ftruncate(fd, static_cast<off_t>(size)) != 0) {
        error.assign(errno, std::generic_category());
    } else if (uint8_t* data = map(fd, size, PROT_READ | PROT_WRITE, error)) {
        memory.reset(new SharedMemory);
        memory->data_ = data;
        memory->size_ = size;
        memory->writable_ = true;
    }
    if (fd >= 0) close(fd);
    return memory;
}

std::unique_ptr<SharedMemory> SharedMemory::open(const std::string& name, size_t min_size, std::error_code& error) {
    error.clear();
    const int fd = ::open(name.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat info {};
    std::unique_ptr<SharedMemory> memory;
    if (fd < 0 || fstat(fd, &info) != 0) {
        error.assign(errno, std::generic_category());
    } else if (!S_ISREG(info.st_mode) || info.st_size <= 0 || static_cast<size_t>(info.st_size) < min_size) {
        error = std::make_error_code(std::errc::invalid_argument);
    } else if (uint8_t* data = map(fd, static_cast<size_t>(info.st_size), PROT_READ, error)) {
        memory.reset(new SharedMemory);
        memory->data_ = data;
        memory->size_ = static_cast<size_t>(info.st_size);
    }
    if (fd >= 0) close(fd);
    return memory;
}

void SharedMemory::remove(const std::string& name) { unlink(name.c_str()); }

SharedMemory::~SharedMemory() { munmap(data_, size_); }

}  // namespace etvr
