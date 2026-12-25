// Files only this user can read, also in folders others can (contributions/private_files.py)
#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace etvr::private_files {

// Leaves the file or folder to its owner (and SYSTEM on Windows) and drops inherited access: mode 0600 / 0700, or a protected
// DACL that also covers a folder's new files. Throws std::filesystem::filesystem_error
void restrict_access(const std::filesystem::path& path, bool directory = false);
// Makes the folder and its parents where missing, then restricts it. Throws std::filesystem::filesystem_error
void make_private_directory(const std::filesystem::path& path);
// Replaces the file whole, through a file beside it that is restricted before it gets any data. On failure the old file stays,
// nothing is left behind and it throws std::filesystem::filesystem_error
void write_private_file(const std::filesystem::path& path, std::string_view data);

// A new private folder, deleted with everything in it at the end (tempfile.TemporaryDirectory)
class TempDir {
public:
    // Inside parent, which must exist; by default the system's temporary folder. Throws std::filesystem::filesystem_error
    explicit TempDir(std::string_view prefix, const std::filesystem::path& parent = {});
    ~TempDir();
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace etvr::private_files
