// ZIP archives of any size, zip64 included, in constant memory (Python's zipfile over miniz).
// Objects belong to one thread at a time. No exception ever crosses miniz's C frames
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "core/paths.hpp"

namespace etvr::zip {

inline constexpr size_t kBlock = 1024 * 1024;

// A corrupt or unsupported archive, or a failed read or write of one
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct Entry {
    uint32_t index = 0;
    std::string name;  // as stored, up to a NUL. Not trusted: may hold any path
    uint64_t size = 0;  // declared, unpacked
    uint16_t method = 8;  // 0 stored, 8 deflated
    bool directory = false;
    bool symlink = false;  // by the Unix mode in the external attributes
    bool encrypted = false;
};

class Reader {
public:
    // An archive in memory, which must stay there as long as the Reader. A type of its own, as text also converts to a path
    struct InMemory {
        std::string_view bytes;
    };

    // Reads the central directory. Throws Error
    explicit Reader(const paths::fs::path& file);
    explicit Reader(InMemory archive);
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    const std::vector<Entry>& entries() const;
    // Hands the unpacked data on in blocks of at most kBlock. Throws Error when the size or CRC is not the declared one
    // (after the last block). What the sink throws ends the read and passes through
    void read(const Entry& entry, const std::function<void(std::string_view block)>& sink);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Deflates every member but videos. Names are UTF-8 with forward slashes
class Writer {
public:
    // Creates or replaces the file. Throws Error, as every member does
    explicit Writer(const paths::fs::path& file);
    // Without finish() the file is left incomplete: the caller deletes it
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // Dated 1980-01-01 00:00:00 with mode 0600, so nothing about this computer is stored
    void add(std::string_view name, std::string_view data);
    // The same for size bytes pulled from read(buffer, capacity), which returns how many it wrote and 0 at the end.
    // Throws Error when that is not size bytes; what read throws passes through
    void add(std::string_view name, uint64_t size, const std::function<size_t(char* buffer, size_t capacity)>& read);
    // A file with its own modification time and mode (ZipFile.write)
    void add_file(std::string_view name, const paths::fs::path& source);
    // Writes the directory and closes. Call once, last
    void finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::zip
