// Where the app finds its files and keeps the user's (utils/user_data.py, utils/misc_utils.py)
#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace etvr::paths {

namespace fs = std::filesystem;

// UTF-8 conversions (path::string() is not UTF-8 on Windows)
std::string to_utf8(const fs::path& path);
fs::path from_utf8(std::string_view text);

std::string env(const char* name);  // UTF-8, "" when unset
fs::path home_dir();
fs::path exe_path();
fs::path exe_dir();

// A bundled file, e.g. resource("assets/models/pfld-sim.onnx"). ETVR_RESOURCE_DIR overrides the folder;
// a build run from the source tree uses the repository's
fs::path resource_dir();
fs::path resource(std::string_view relative);

// %LOCALAPPDATA%\EyeTrackVR
fs::path windows_data_home();
// The folder for the user's settings and calibration files; empty means the working directory
const fs::path& user_data_dir();
fs::path user_data(std::string_view name);
// A Windows build placed by the installer, whose folder users can't write
bool is_installed_build();

// Copies the user's files from the first legacy folder with settings into new_dir, once. Returns the folder to use
fs::path migrate(const fs::path& new_dir, const std::vector<fs::path>& legacy_dirs);

// Renames, also over a file. Windows refuses that while something reads either one, such as a virus scanner: tries again until
// time is up. Throws std::filesystem::filesystem_error
void replace(const fs::path& from, const fs::path& to, double timeout_s = 0.2);
inline constexpr double kVirusScanS = 5.0;  // for a large file written just now
// Writes through a temporary file and replace(). Throws std::filesystem::filesystem_error
void atomic_write(const fs::path& path, std::string_view data);
// Throws std::filesystem::filesystem_error
std::string read_file(const fs::path& path);

}  // namespace etvr::paths
