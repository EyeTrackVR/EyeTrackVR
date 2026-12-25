// "Run in background": cameras stay off while no VR game runs and the window is closed (background_mode.py)
#pragma once
#include <optional>

#include "core/config.hpp"

namespace etvr {

inline constexpr double kStopGraceS = 20.0;
inline constexpr double kBackgroundCheckIntervalS = 1.0;

// Decides whether tracking should run. One thread
class TrackingGate {
public:
    explicit TrackingGate(double grace_s = kStopGraceS) : grace_s_(grace_s) {}
    // enabled: gui_background_mode. game_running: a VR game runs. now: now_s()
    bool update(bool enabled, bool window_visible, bool game_running, double now);

private:
    double grace_s_;
    std::optional<double> last_needed_;
};

// Start minimized: launched at sign-in (background_arg: the login autostart argument was given) with the option on,
// and set up already, since the first-run wizard must be seen
bool start_hidden(bool background_arg, const Settings& settings);

}  // namespace etvr
