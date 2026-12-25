// The output gaze live in the headset, over a reference dot (utils/gaze_preview.py and its run in overlay_calibration.py)
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>

#include "calibration/overlay_launch.hpp"
#include "calibration/run_tools.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "core/sync.hpp"

namespace etvr {

inline constexpr double kPreviewEyeStaleS = 0.25;  // an eye silent for this long no longer counts

// Sends each output gaze sample to the overlay, both eyes averaged. Any thread. Failed sends are ignored: the overlay is
// gone, and the run notices
class GazePreviewStream {
public:
    // Takes the gaze limits and osc_invert_eye_close as they are now. The overlay must outlive it
    GazePreviewStream(const Settings& settings, Overlay& overlay, std::function<double()> now = now_s);

    // info.x, y: output gaze -1..1; blink: openness as sent. Samples that are not finite are skipped.
    // single_eye: one eye's samples stand for both
    void feed(EyeId eye, const EyeInfo& info, bool single_eye);
    void send_text(const std::string& text);
    void quit();

private:
    struct Sample {
        double x, y, openness, time;
    };
    void send(int32_t code, std::initializer_list<float> values);

    const double yaw_max_deg_, pitch_up_deg_, pitch_down_deg_;
    const bool invert_close_;
    Overlay& overlay_;
    std::function<double()> now_;
    std::mutex mutex_;  // eyes_
    std::map<EyeId, Sample> eyes_;
};

class GazePreview {
public:
    // Shows the gaze until request_stop() or until the overlay is closed. Blocks: on its own thread, with the overlay taken
    // (OverlayRuns does both). Failures are logged and, with notify, told to the user; nothing is thrown
    void run(const Settings& settings, bool notify, const RunTools& tools);
    // Any thread. Before run() has begun it ends that one at once
    void request_stop() { stop_.set(); }
    // Forgets an earlier request_stop(). For the starter of the next run(), once the last one has ended
    void clear_stop() { stop_.clear(); }

    // The OSC sender's thread, for every output sample. Does nothing while no preview is up
    void feed(EyeId eye, const EyeInfo& info, bool single_eye);

private:
    std::atomic<bool> streaming_{false};  // stream_ is set: keeps feed() free of the lock
    std::mutex mutex_;                    // stream_
    GazePreviewStream* stream_ = nullptr;
    Event stop_;
};

}  // namespace etvr
