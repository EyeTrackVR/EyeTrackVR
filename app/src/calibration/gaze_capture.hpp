// Following the raw NEXT gaze while the overlay shows dots: waiting until it rests on a dot (gaze_capture.py)
#pragma once
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "core/clock.hpp"
#include "core/eye.hpp"
#include "calibration/overlay_launch.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr {

inline constexpr double kOpenLid = 0.3;  // see open_lid
inline constexpr double kSettleS = 0.2;  // how long the gaze must stay to count as resting
inline constexpr double kRestCeiling = 0.05;      // raw gaze: a larger scatter is never rest
inline constexpr double kUnrestedCeiling = 0.15;  // nor, for steadiest_stretch, good enough to stand in

// The lid reading from which a frame counts as open-eyed, from the lids of a run: half the usual one, within 0.05..kOpenLid.
// Frames below it are blinks, not gaze
double open_lid(std::vector<double> lids);

// The raw gaze of the eyes during one run. For the run's thread; the eyes go on tracking on theirs
class GazeTrace {
public:
    struct EyeFrames {
        CalibrationEye* eye;
        std::vector<TraceFrame> frames;
    };

    // Starts tracing. The eyes must outlive it. now and sleep: RunTools'
    explicit GazeTrace(std::span<CalibrationEye* const> eyes, std::function<double()> now = now_s,
                       std::function<void(double)> sleep = sleep_s);
    ~GazeTrace();  // close()
    GazeTrace(const GazeTrace&) = delete;
    GazeTrace& operator=(const GazeTrace&) = delete;

    const std::vector<CalibrationEye*>& eyes() const { return eyes_; }
    // Every eye's frames with start <= time <= end, in the order of eyes()
    std::vector<EyeFrames> frames(double start, double end = std::numeric_limits<double>::infinity()) const;
    // open_lid of this eye's trace so far
    double open_lid(const CalibrationEye& eye);
    // How far from their middle 90% of the open-eye frames of a stretch stay, in raw gaze: the worst eye's. An eye with
    // fewer than 3 says nothing; infinity when none says anything
    double scatter(double start, double end = std::numeric_limits<double>::infinity());

    // Blocks until the gaze has rested for rest_s: scatter within 3 times the steadiest of this run. False after timeout_s
    // or when stopped
    bool wait_until_resting(double timeout_s, double rest_s = kSettleS, const KeepGoing& keep_going = {});
    // After a wait that failed: the (start, end) of its steadiest rest_s. nullopt when even that was moving
    std::optional<std::pair<double, double>> steadiest_stretch() const;

    // Stops tracing and hands back the whole traces. Again: empty
    std::map<EyeId, std::vector<TraceFrame>> close();

private:
    struct Stretch {
        double scatter, start, end;
    };
    struct LidLevel {
        size_t frames = 0;  // the trace's length when it was taken
        double level = kOpenLid;
    };

    std::vector<CalibrationEye*> eyes_;
    std::function<double()> now_;
    std::function<void(double)> sleep_;
    double steadiest_ = std::numeric_limits<double>::infinity();
    std::optional<Stretch> stretch_;
    std::map<const CalibrationEye*, LidLevel> open_lids_;
    bool closed_ = false;
};

}  // namespace etvr
