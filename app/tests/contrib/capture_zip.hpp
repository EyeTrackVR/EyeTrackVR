// Captures as the recorder packs them, and the key pair the tests encrypt to
#pragma once
#include <algorithm>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "contrib/bundles.hpp"
#include "core/paths.hpp"
#include "platform/zip.hpp"

namespace capture_test {

inline constexpr const char* kIdentity = "AGE-SECRET-KEY-1LZDRQGA7T3QFKFNWHDESUQ2CFKM5DWT4H6ZCMF5L8827QC5ZQAZQU74H7S";
inline constexpr const char* kRecipient = "age1fn2tr5k02hcdt8hmm80qy7nqpql36qrr4g7xu6aejeks68yxvd0sp044ke";
inline constexpr const char* kManifest = R"({"schema": "etvr-capture-v1", "eyes": []})";
inline constexpr const char* kFrameName = "v6_Abc123456_Left_01_gaze.png";

inline std::string random_bytes(size_t size, unsigned seed = 1) {
    std::mt19937 random(seed);
    std::string out(size, '\0');
    std::generate(out.begin(), out.end(), [&] { return static_cast<char>(random()); });
    return out;
}

// A PNG's signature and header, then bytes that don't compress
inline std::string frame(size_t size = 25000, unsigned char width = 240) {
    std::string out("\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\0\0\0\0\xF0\x08\0\0\0\0", 29);
    out[19] = static_cast<char>(width);
    return out + random_bytes(size);
}

using Members = std::vector<std::pair<std::string, std::string>>;
inline void write_zip(const etvr::paths::fs::path& file, const Members& members) {
    etvr::zip::Writer writer(file);
    for (const auto& [name, data] : members) writer.add(name, data);
    writer.finish();
}
inline std::map<std::string, std::string> read_zip(const etvr::paths::fs::path& file) {
    etvr::zip::Reader reader(file);
    std::map<std::string, std::string> members;
    for (const auto& entry : reader.entries())
        reader.read(entry, [&, name = entry.name](std::string_view block) { members[name] += block; });
    return members;
}

}  // namespace capture_test
