#include "platform/private_files.hpp"

#include <random>
#include <system_error>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "platform/private_files_detail.hpp"

namespace etvr::private_files {
namespace {

namespace fs = std::filesystem;

std::string random_name() {
    static constexpr char kLetters[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device random;
    std::string name(12, ' ');
    for (char& c : name) c = kLetters[random() % 36];
    return name;
}

}  // namespace

void make_private_directory(const fs::path& path) {
    fs::create_directories(path);
    restrict_access(path, true);
}

void write_private_file(const fs::path& path, std::string_view data) {
    fs::path temporary = path;
    temporary += paths::from_utf8("." + random_name() + ".tmp");
    detail::create_private_file(temporary, data);
    std::error_code ec;
    // Windows refuses the replace while a reader holds the target open; that clears within milliseconds
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (attempt) sleep_s(0.02);
        fs::rename(temporary, path, ec);
        if (!ec) return;
    }
    std::error_code ignored;
    fs::remove(temporary, ignored);
    throw fs::filesystem_error("cannot replace", path, ec);
}

TempDir::TempDir(std::string_view prefix, const fs::path& parent) {
    const fs::path folder = parent.empty() ? fs::temp_directory_path() : parent;
    for (int attempt = 0;; ++attempt) {
        path_ = folder / paths::from_utf8(std::string(prefix) + random_name());
        const std::error_code error = detail::create_private_directory(path_);
        if (!error) return;
        if (error != std::errc::file_exists || attempt == 100) throw fs::filesystem_error("cannot create", path_, error);
    }
}

TempDir::~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
}

}  // namespace etvr::private_files
