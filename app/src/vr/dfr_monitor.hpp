// The app's SteamVR companion, a process of its own ("--dfr-monitor <port>") with its own OpenVR session: reports the game in
// front and shows the dashboard panel (ovr/dfr_monitor.py). It talks JSON lines over a loopback TCP connection to the app:
//   to the app: {"type": "scene", "pid"[, "key", "name", "exe"]}, {"type": "hmd", "left": [4], "right": [4]},
//               {"type": "action", "name"[, "key", "value"]}, {"type": "error", "message"}, {"type": "quit"}
//   from it:    {"type": "state", ...}, see dashboard::PanelState
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "core/config.hpp"
#include "core/sync.hpp"
#include "vr/vr_dashboard.hpp"

namespace etvr {

class OpenVrSession;

namespace dfr_monitor {

inline constexpr const char* kArgument = "--dfr-monitor";

struct Options {
    std::function<std::unique_ptr<OpenVrSession>()> open;  // empty: open_openvr
    std::function<std::string(int pid)> exe_of;            // empty: process::executable_of on Windows, else ""
    ReadGaze read_gaze;                                    // for the gaze marker; empty: the real block
    double scene_poll_s = 0.5;
    double tick_s = 0.05;           // clicks and messages from the app
    double marker_tick_s = 1.0 / 90;  // while the gaze marker shows
};

// The whole process: connects to the app and returns its exit code once SteamVR quits or the app closes the connection.
// 1 when either can't be reached. Never throws
int run(int port, const Options& options = {});

// The app closed the connection
struct AppGone : std::exception {
    const char* what() const noexcept override { return "the app closed the connection"; }
};
// The loop behind it, until stop is set or SteamVR quits. emit sends a message and may throw AppGone, which passes through;
// inbox holds the app's messages. Blocks
int monitor(const std::function<void(const Json&)>& emit, const Event& stop, BoundedQueue<Json>& inbox, const Options& options = {});

}  // namespace dfr_monitor
}  // namespace etvr
