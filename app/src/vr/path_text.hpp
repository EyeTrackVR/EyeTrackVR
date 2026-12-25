// Paths as text, compared the way Python's os.path and ntpath do. For paths of another system, or from other programs' files
#pragma once
#include <string>
#include <string_view>

#include "core/paths.hpp"

namespace etvr::path_text {

// Lower case as Windows file names compare; only ASCII letters on other systems
std::string lower(std::string_view text);
// ntpath.normcase: equal for two spellings of a Windows path, on any system
std::string windows_key(std::string_view path);
// os.path.normcase(os.path.normpath()): equal for two spellings of a path of this system
std::string native_key(const paths::fs::path& path);
// ntpath.basename: the part after the last \ or /
std::string_view windows_name(std::string_view path);
// A path as this system writes it, UTF-8
std::string native_text(paths::fs::path path);

}  // namespace etvr::path_text
