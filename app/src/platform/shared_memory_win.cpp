#include "platform/win_util.hpp"

#include <algorithm>

#include "platform/shared_memory.hpp"

namespace etvr {
namespace {

// The mapping's real size: whole pages. 0 when it can't be told
size_t region_size(const void* view) {
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(view, &info, sizeof(info)) && info.State == MEM_COMMIT ? info.RegionSize : 0;
}

}  // namespace

std::unique_ptr<SharedMemory> SharedMemory::create(const std::string& name, size_t size, std::error_code& error) {
    error.clear();
    const uint64_t bytes = size;
    win::Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(bytes >> 32),
                                           static_cast<DWORD>(bytes & 0xFFFFFFFF), win::wide(name).c_str()));
    // Fails when another program made a smaller one under this name
    void* view = mapping ? MapViewOfFile(mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, size) : nullptr;
    if (!view) {
        error = win::last_error();
        return nullptr;
    }
    std::unique_ptr<SharedMemory> memory(new SharedMemory);
    memory->mapping_ = mapping.release();
    memory->data_ = static_cast<uint8_t*>(view);
    memory->size_ = std::max(size, region_size(view));
    memory->writable_ = true;
    return memory;
}

std::unique_ptr<SharedMemory> SharedMemory::open(const std::string& name, size_t min_size, std::error_code& error) {
    error.clear();
    const win::Handle mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, win::wide(name).c_str()));
    void* view = mapping ? MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (!view) {
        error = win::last_error();
        return nullptr;
    }
    std::unique_ptr<SharedMemory> memory(new SharedMemory);
    memory->data_ = static_cast<uint8_t*>(view);
    memory->size_ = region_size(view);
    if (memory->size_ == 0 || memory->size_ < min_size) {
        error = std::make_error_code(std::errc::invalid_argument);
        return nullptr;
    }
    return memory;
}

void SharedMemory::remove(const std::string&) {}

SharedMemory::~SharedMemory() {
    UnmapViewOfFile(data_);
    if (mapping_) CloseHandle(mapping_);
}

}  // namespace etvr
