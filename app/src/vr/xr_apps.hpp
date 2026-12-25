// OpenXR apps as EyeTrackVR's OpenXR layer reports them, one JSON file each (ovr/xr_apps.py, native/openxr_layer/src/status.h).
// Any thread
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/paths.hpp"

namespace etvr::xr_apps {

inline constexpr int64_t kGazeRecentMs = 3000;  // the layer reports gaze reads at most once a second
inline constexpr size_t kMaxFiles = 64;
inline constexpr size_t kMaxFileBytes = 16 * 1024;
inline constexpr double kUnseenDeleteS = 24 * 3600;  // Linux: when reports for pids not visible here are deleted

inline constexpr const char* kGazeEtvr = "etvr";
inline constexpr const char* kGazeRuntime = "runtime";
inline constexpr const char* kGazeNone = "none";

int64_t unix_ms();  // now

struct XrApp {
    int pid = 0;
    std::string key;  // report file name, "<pid>-<n>"
    std::string exe;
    std::string app;  // XrApplicationInfo's name
    std::string engine;
    std::string runtime;
    std::string system;
    std::string graphics;  // "d3d11", "vulkan"...
    bool eye_gaze_enabled = false;
    bool quad_views_requested = false;
    std::string gaze_source = kGazeNone;  // kGaze...
    bool gaze_published = false;
    std::optional<bool> supports_reported;  // supportsEyeGazeInteraction as the layer last answered
    bool qvf = false;                       // Quad-Views-Foveated is in the app
    int64_t qvf_gaze_reads = 0;
    int64_t app_gaze_reads = 0;
    int64_t last_gaze_unix_ms = 0;  // 0: never
    int64_t updated_unix_ms = 0;

    std::string name() const;      // for display, never empty
    std::string exe_name() const;  // file name, lower case
    // Gaze was located for this app within kGazeRecentMs
    bool gaze_recent(int64_t now_ms = unix_ms()) const;
};

// ETVR_XR_STATUS_DIR, else the layer's folder on this OS; "" on macOS
paths::fs::path status_dir();

// One report, or nullopt if it isn't one. Fields of a wrong type keep their defaults
std::optional<XrApp> parse(std::string_view text, const std::string& key = "");

struct ReadOptions {
    std::function<bool(int pid)> alive;          // empty: process::pid_alive
    std::function<std::string(int pid)> exe_of;  // empty: process::executable_of. "": can't tell, trust the pid
    bool cleanup = true;                         // delete the reports of apps that are gone
    bool keep_unseen_a_day;                      // Linux: their process may live in another PID namespace (Flatpak Steam)
    ReadOptions();                               // keep_unseen_a_day: true except on Windows
};
// The live apps, most recently updated first
std::vector<XrApp> read_apps(const paths::fs::path& directory = status_dir(), const ReadOptions& options = {});

// The report that best describes a process: the one served gaze, else the newest. Points into apps
const XrApp* for_pid(const std::vector<XrApp>& apps, int pid);
// The app most likely in the headset: reading gaze, else served gaze, else the newest. nullptr when there are none
const XrApp* foreground(const std::vector<XrApp>& apps, int64_t now_ms = unix_ms());

}  // namespace etvr::xr_apps
