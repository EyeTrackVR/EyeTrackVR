// Named memory shared with other programs: the gaze block, the PSVR2 Toolkit's pictures (mmap, OpenFileMapping)
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>

namespace etvr {

// The name is a mapping's name on Windows ("Local\\EyeTrackVR.Gaze.v1") and a file's path elsewhere
// ("/dev/shm/eyetrackvr_gaze_v1", in tests any file). Reading and writing need no lock here; one thread closes it
class SharedMemory {
public:
    // Makes it, or opens the one that exists without clearing it, for reading and writing. Files get mode 0600 and exactly
    // this size. nullptr with the reason in error on failure
    static std::unique_ptr<SharedMemory> create(const std::string& name, size_t size, std::error_code& error);
    // Opens an existing one for reading and never makes it. min_size 0 takes any size. nullptr on failure, with error comparing equal to
    // std::errc::no_such_file_or_directory (it isn't there), permission_denied, or anything else (it is there but can't be
    // used, e.g. smaller than min_size: invalid_argument)
    static std::unique_ptr<SharedMemory> open(const std::string& name, size_t min_size, std::error_code& error);
    // Deletes the file. On Windows memory goes with its last user, so this does nothing
    static void remove(const std::string& name);

    ~SharedMemory();  // unmaps; the memory itself stays
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;

    // Bytes mapped. Windows gives whole pages, so this can be more than was asked for
    size_t size() const { return size_; }
    const uint8_t* data() const { return data_; }
    uint8_t* writable_data();  // throws std::logic_error when opened for reading
    // Bounds-checked: throw std::out_of_range
    void read(size_t offset, void* out, size_t count) const;
    // One aligned little-endian word, for sequence counters: the load acquires, the store releases. A writer that marks its
    // data unstable first must also call std::atomic_thread_fence(release) after that store, a reader fence(acquire) before
    // its second load
    uint32_t load_u32(size_t offset) const;
    void store_u32(size_t offset, uint32_t value);

private:
    SharedMemory() = default;
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
    bool writable_ = false;
    void* mapping_ = nullptr;  // Windows, the writer's: the name is gone once no handle is open, even while views are
};

}  // namespace etvr
