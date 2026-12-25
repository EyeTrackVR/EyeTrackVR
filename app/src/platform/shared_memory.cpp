#include "platform/shared_memory.hpp"

#include <atomic>
#include <cstring>
#include <stdexcept>

namespace etvr {
namespace {

static_assert(std::atomic<uint32_t>::is_always_lock_free && sizeof(std::atomic<uint32_t>) == 4);

void check(size_t offset, size_t count, size_t size) {
    if (offset > size || count > size - offset) throw std::out_of_range("outside the shared memory");
}
void check_word(size_t offset, size_t size) {
    check(offset, 4, size);
    if (offset % 4) throw std::out_of_range("unaligned word in the shared memory");
}

}  // namespace

uint8_t* SharedMemory::writable_data() {
    if (!writable_) throw std::logic_error("the shared memory is open for reading");
    return data_;
}

void SharedMemory::read(size_t offset, void* out, size_t count) const {
    check(offset, count, size_);
    std::memcpy(out, data_ + offset, count);
}

uint32_t SharedMemory::load_u32(size_t offset) const {
    check_word(offset, size_);
    return reinterpret_cast<const std::atomic<uint32_t>*>(data_ + offset)->load(std::memory_order_acquire);
}

void SharedMemory::store_u32(size_t offset, uint32_t value) {
    check_word(offset, size_);
    reinterpret_cast<std::atomic<uint32_t>*>(writable_data() + offset)->store(value, std::memory_order_release);
}

}  // namespace etvr
