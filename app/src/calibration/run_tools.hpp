// What the overlay runs use from outside themselves, so tests can run them on a scripted overlay and clock
#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include "calibration/overlay_launch.hpp"

namespace etvr {

// The sounds and the speech have hooks of their own (platform/sound.hpp, platform/tts.hpp)
struct RunTools {
    OverlayLauncher launch;                              // launch_overlay
    std::function<bool(std::string_view mode)> supports;  // overlay_supports
    KeepGoing keep_going;                                // overlay_keep_going of core/calibration_state
    std::function<double()> now;                         // now_s. Also the time base of TraceFrame and PassRecord
    std::function<void(double seconds)> sleep;           // sleep_s
    std::filesystem::path log_dir;                       // log::directory(): Smart Calib's recordings go to smartcal/ in it

    static RunTools real();
};

// Shows a text for a few seconds as a small card over the running game. Blocks until it has gone. on_shown: when it
// comes up, on this thread. False when it was not shown: no text, a program without that mode, no SteamVR, or stopped
bool show_toast(const RunTools& tools, const std::string& text, bool success = true, const KeepGoing& keep_going = {},
                const std::function<void()>& on_shown = {});
// Tells the user in the headset how work in the background ended. The success sound plays once, card or not. Blocks as
// show_toast does
void announce(const RunTools& tools, const std::string& text, bool success = true, const KeepGoing& keep_going = {});

}  // namespace etvr
