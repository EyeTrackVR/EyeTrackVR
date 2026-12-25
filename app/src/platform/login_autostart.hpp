// Starting EyeTrackVR minimized when the user signs in: a Run value on Windows, an autostart entry on Linux
// (utils/login_autostart.py). Any thread
#pragma once
#include <filesystem>
#include <string>
#include <vector>

#include "platform/registry.hpp"

namespace etvr::login_autostart {

inline constexpr const char* kBackgroundArg = "--background";
inline constexpr const char* kRunKey = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr const char* kValueName = "EyeTrackVR";
inline constexpr const char* kDesktopName = "eyetrackvr-background.desktop";

bool supported();  // false on macOS
bool is_enabled();
// Adds the entry, pointing at this copy of the app, or removes it. False when unsupported or (logged) when it fails
bool set_enabled(bool enabled);

// ---- What the above is made of
std::vector<std::string> launch_args();  // {exe, --background}
std::string desktop_entry(const std::vector<std::string>& args);
std::filesystem::path desktop_path();  // $XDG_CONFIG_HOME (or ~/.config)/autostart/kDesktopName
// Write only what differs. Throw std::system_error, sync_desktop its subclass std::filesystem::filesystem_error
void sync_run_value(Registry& registry, bool enabled, const std::string& command);
void sync_desktop(const std::filesystem::path& file, bool enabled, const std::string& entry);

}  // namespace etvr::login_autostart
