#include "core/paths.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <system_error>

#include "core/clock.hpp"
#include "core/log.hpp"

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace etvr::paths {
namespace {

const log::Logger logger("user_data");
constexpr const char* kSettingsName = "eyetrack_settings.json";

[[noreturn]] void fail(const char* what, const fs::path& path, int code = errno) {
    throw fs::filesystem_error(what, path, std::error_code(code, std::generic_category()));
}

fs::path temporary_beside(const fs::path& path, const char* suffix) {
    static thread_local std::mt19937_64 random(std::random_device{}());
    return fs::path(path) += from_utf8("." + std::to_string(random()) + suffix);
}

void write_synced(const fs::path& path, std::string_view data) {
#ifdef _WIN32
    FILE* file = _wfopen(path.c_str(), L"wbx");
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE* file = fd < 0 ? nullptr : fdopen(fd, "wb");
#endif
    if (!file) fail("cannot create", path);
    const bool written = fwrite(data.data(), 1, data.size(), file) == data.size() && fflush(file) == 0;
#ifdef _WIN32
    const bool synced = _commit(_fileno(file)) == 0;
#else
    const bool synced = fsync(fileno(file)) == 0;
#endif
    const int code = errno;
    if (fclose(file) != 0 || !written || !synced) fail("cannot write", path, code);
}

fs::path resolve_user_data_dir() {
    std::error_code ec;
#ifdef _WIN32
    const bool installed = is_installed_build();
    if (!installed && fs::exists(kSettingsName, ec)) return {};
    const fs::path path = windows_data_home();
#else
    if (fs::exists(kSettingsName, ec)) return {};
#ifdef __APPLE__
    const fs::path path = home_dir() / "Library/Application Support/EyeTrackVR";
#else
    const std::string config = env("XDG_CONFIG_HOME");
    const fs::path path = (config.empty() ? home_dir() / ".config" : from_utf8(config)) / "EyeTrackVR";
#endif
#endif
    fs::create_directories(path, ec);
    if (!fs::is_directory(path, ec)) {
        logger.warning("Cannot create {}, using the working directory", to_utf8(path));
        return {};
    }
#ifdef _WIN32
    if (installed) return migrate(path, {exe_dir(), fs::current_path(ec)});
#endif
    return path;
}

}  // namespace

std::string to_utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
fs::path from_utf8(std::string_view text) { return fs::path(std::u8string(text.begin(), text.end())); }

std::string env(const char* name) {
#ifdef _WIN32
    const std::wstring wide = from_utf8(name).wstring();
    const wchar_t* value = _wgetenv(wide.c_str());
    return value ? to_utf8(fs::path(value)) : std::string();
#else
    const char* value = std::getenv(name);
    return value ? value : "";
#endif
}

fs::path home_dir() {
#ifdef _WIN32
    return from_utf8(env("USERPROFILE"));
#else
    return from_utf8(env("HOME"));
#endif
}

fs::path exe_path() {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    buffer.resize(GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size())));
    return fs::path(buffer);
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    _NSGetExecutablePath(buffer.data(), &size);
    std::error_code ec;
    return fs::weakly_canonical(fs::path(buffer.c_str()), ec);
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec);
#endif
}
fs::path exe_dir() { return exe_path().parent_path(); }

fs::path resource_dir() {
    static const fs::path dir = [] {
        if (const std::string wanted = env("ETVR_RESOURCE_DIR"); !wanted.empty()) return from_utf8(wanted);
        std::error_code ec;
        for (const fs::path& candidate : {exe_dir(), exe_dir().parent_path() / "Resources", from_utf8(ETVR_DEV_RESOURCES)})
            if (!candidate.empty() && fs::exists(candidate / "lang" / "en.toml", ec)) return candidate;
        return exe_dir();
    }();
    return dir;
}
fs::path resource(std::string_view relative) { return resource_dir() / from_utf8(relative); }

fs::path windows_data_home() {
    const std::string local = env("LOCALAPPDATA");
    return (local.empty() ? home_dir() / "AppData" / "Local" : from_utf8(local)) / "EyeTrackVR";
}

bool is_installed_build() {
#ifdef _WIN32
    const fs::path dir = exe_dir();
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::wstring name = entry.path().filename().wstring();
        std::transform(name.begin(), name.end(), name.begin(), ::towlower);
        if (name.starts_with(L"unins") && entry.path().extension() == L".exe") return true;
    }
    for (const char* variable : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"}) {
        std::wstring root = from_utf8(env(variable)).wstring();
        if (root.empty()) continue;
        root += L'\\';
        const std::wstring inside = dir.wstring() + L'\\';
        if (inside.size() > root.size() && _wcsnicmp(inside.c_str(), root.c_str(), root.size()) == 0) return true;
    }
#endif
    return false;
}

fs::path migrate(const fs::path& new_dir, const std::vector<fs::path>& legacy_dirs) {
    std::error_code ec;
    if (fs::exists(new_dir / kSettingsName, ec)) return new_dir;
    const auto source = std::find_if(legacy_dirs.begin(), legacy_dirs.end(),
                                     [&](const fs::path& dir) { return fs::is_regular_file(dir / kSettingsName, ec); });
    if (source == legacy_dirs.end()) return new_dir;
    std::vector<fs::path> names{"eyetrack_settings.backup"};
    for (const auto& entry : fs::directory_iterator(*source, ec)) {
        const std::string name = to_utf8(entry.path().filename());
        const auto matches = [&](std::string_view start, std::string_view end) {
            return name.size() >= start.size() + end.size() && name.starts_with(start) && name.ends_with(end);
        };
        if (matches("RANSAC_BLINK_", ".cfg") || matches("IBO_", ".png") || matches("EBPD_", ".png")) names.push_back(entry.path().filename());
    }
    names.emplace_back(kSettingsName);  // last: its presence marks the migration as done
    try {
        for (const fs::path& name : names) {
            const fs::path target = new_dir / name;
            if (!fs::is_regular_file(*source / name, ec) || fs::exists(target, ec)) continue;
            const fs::path temporary = temporary_beside(target, ".migrating");
            write_synced(temporary, read_file(*source / name));
            fs::create_hard_link(temporary, target, ec);  // never replaces a file another copy migrated first
            if (ec && !fs::exists(target)) fs::rename(temporary, target);
            fs::remove(temporary, ec);
        }
    } catch (const std::exception& e) {
        logger.warning("Could not copy settings from {} to {}, still using the old folder: {}", to_utf8(*source), to_utf8(new_dir), e.what());
        return *source;
    }
    logger.info("Copied settings from {} to {}; the originals were left in place", to_utf8(*source), to_utf8(new_dir));
    return new_dir;
}

const fs::path& user_data_dir() {
    static const fs::path dir = resolve_user_data_dir();
    return dir;
}
fs::path user_data(std::string_view name) { return user_data_dir() / from_utf8(name); }

void replace(const fs::path& from, const fs::path& to, double timeout_s) {
#ifdef _WIN32
    const double deadline = now_s() + timeout_s;
#else
    const double deadline = 0;  // nothing that waiting would help
    (void)timeout_s;
#endif
    for (std::error_code ec;; sleep_s(0.02)) {
        fs::rename(from, to, ec);
        if (!ec) return;
        if (now_s() >= deadline) throw fs::filesystem_error("cannot replace", to, ec);
    }
}

void atomic_write(const fs::path& path, std::string_view data) {
    const fs::path temporary = temporary_beside(path, ".tmp");
    std::error_code ec;
    try {
        write_synced(temporary, data);
        replace(temporary, path);
    } catch (...) {
        fs::remove(temporary, ec);
        throw;
    }
}

std::string read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) fail("cannot open", path, errno ? errno : ENOENT);
    std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (file.bad()) fail("cannot read", path, EIO);
    return data;
}

}  // namespace etvr::paths
