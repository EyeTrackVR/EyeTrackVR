#include "platform/login_autostart.hpp"

#include <algorithm>
#include <cerrno>
#include <fstream>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "platform/process.hpp"

namespace etvr::login_autostart {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("login_autostart");

std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) text.replace(at, from.size(), to);
    return text;
}

// One argument of an Exec line (the XDG Desktop Entry spec)
std::string desktop_quote(const std::string& arg) {
    const std::string percent = replace_all(arg, "%", "%%");
    if (!arg.empty() && arg.find_first_of(" \t\n\"'\\><~|&;$*?#()`") == std::string::npos) return percent;
    std::string quoted = "\"";
    for (const char c : percent) {
        if (c == '\\' || c == '"' || c == '`' || c == '$') quoted += '\\';
        quoted += c;
    }
    return quoted + '"';
}

}  // namespace

bool supported() { return !os::kIsMac; }

bool is_enabled() {
    if (os::kIsWindows) return system_registry().get(Registry::Root::CurrentUser, kRunKey, kValueName).has_value();
    std::error_code ec;
    return os::kIsLinux && fs::is_regular_file(desktop_path(), ec);
}

bool set_enabled(bool enabled) {
    if (!supported()) return false;
    try {
        if (os::kIsWindows) {
            sync_run_value(system_registry(), enabled, process::windows_command_line(launch_args()));
        } else {
            sync_desktop(desktop_path(), enabled, desktop_entry(launch_args()));
        }
        return true;
    } catch (const std::exception& e) {
        logger.warning("Could not {} the sign-in start entry: {}", enabled ? "add" : "remove", e.what());
        return false;
    }
}

std::vector<std::string> launch_args() { return process::self_command({kBackgroundArg}); }

std::string desktop_entry(const std::vector<std::string>& args) {
    std::string entry =
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=EyeTrackVR\n"
        "Comment=Start EyeTrackVR in the background; it tracks while a VR game runs\n"
        "Exec=";
    for (size_t i = 0; i < args.size(); ++i) entry += (i ? " " : "") + desktop_quote(args[i]);
    if (!args.empty()) entry += "\nPath=" + paths::to_utf8(paths::from_utf8(args[0]).parent_path());  // a plain string, never quoted
    return entry + "\nTerminal=false\nX-GNOME-Autostart-enabled=true\n";
}

fs::path desktop_path() {
    const std::string config = paths::env("XDG_CONFIG_HOME");
    return (config.empty() ? paths::home_dir() / ".config" : paths::from_utf8(config)) / "autostart" / kDesktopName;
}

void sync_run_value(Registry& registry, bool enabled, const std::string& command) {
    if (enabled) {
        if (registry.get_string(Registry::Root::CurrentUser, kRunKey, kValueName) != command) {
            registry.set_string(kRunKey, kValueName, command);
        }
    } else if (registry.get(Registry::Root::CurrentUser, kRunKey, kValueName)) {
        registry.remove(kRunKey, kValueName);
    }
}

void sync_desktop(const fs::path& file, bool enabled, const std::string& entry) {
    if (!enabled) {
        fs::remove(file);
        return;
    }
    std::error_code ec;
    if (fs::is_regular_file(file, ec) && paths::read_file(file) == entry) return;
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);  // in place: the file may be a link into the user's dotfiles
    if (!(out << entry << std::flush)) throw fs::filesystem_error("cannot write", file, std::error_code(errno ? errno : EIO, std::generic_category()));
}

}  // namespace etvr::login_autostart
