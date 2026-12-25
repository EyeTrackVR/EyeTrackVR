#include "vr/path_text.hpp"

#include <algorithm>

#include "platform/os.hpp"
#ifdef _WIN32
#include "platform/win_util.hpp"
#endif

namespace etvr::path_text {

std::string lower(std::string_view text) {
#ifdef _WIN32
    std::wstring wide = win::wide(text);
    if (wide.empty()) return "";
    // In place: this mapping never changes the length
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.data(), static_cast<int>(wide.size()), wide.data(),
                  static_cast<int>(wide.size()), nullptr, nullptr, 0);
    return win::utf8(wide);
#else
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; });
    return out;
#endif
}

std::string windows_key(std::string_view path) {
    std::string key = lower(path);
    std::replace(key.begin(), key.end(), '/', '\\');
    return key;
}

std::string native_key(const paths::fs::path& path) {
    paths::fs::path normal = path.lexically_normal();
    if (!normal.has_filename() && normal != normal.root_path()) normal = normal.parent_path();
    const std::string text = paths::to_utf8(normal);
    return os::kIsWindows ? windows_key(text) : text;
}

std::string_view windows_name(std::string_view path) {
    const size_t at = path.find_last_of("\\/");
    if (at != std::string_view::npos) return path.substr(at + 1);
    return path.size() >= 2 && path[1] == ':' ? path.substr(2) : path;
}

std::string native_text(paths::fs::path path) { return paths::to_utf8(path.make_preferred()); }

}  // namespace etvr::path_text
