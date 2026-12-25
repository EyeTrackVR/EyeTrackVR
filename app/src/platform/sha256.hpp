// SHA-256 for downloads and uploads (hashlib)
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace etvr {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t size);
    void update(std::string_view data) { update(data.data(), data.size()); }
    // The digest so far, 64 lower-case hex digits. update() may go on afterwards
    std::string hex_digest() const;

private:
    std::array<uint32_t, 8> state_;
    std::array<uint8_t, 64> block_;
    uint64_t length_ = 0;  // bytes hashed
};

std::string sha256_hex(std::string_view data);
// Reads in blocks. Throws std::filesystem::filesystem_error
std::string sha256_file(const std::filesystem::path& path);

}  // namespace etvr
