// What a calibration run needs from an eye's tracker. EyeProcessor is the real one; tests of the runs use their own.
// The runs call it from their thread while the eye's tracking thread goes on: every method is safe on any thread and
// returns at once, except where it says that it saves
#pragma once
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "core/eye.hpp"
#include "next/smartcal_fit.hpp"
#include "next/smartcal_math.hpp"

namespace etvr {

// The raw gaze of one tracked frame, before every filter, calibration and recenter
struct TraceFrame {
    double time = 0.0;  // now_s() when it was tracked
    smartcal::Sample sample;
};

class CalibrationEye {
public:
    virtual ~CalibrationEye() = default;

    virtual EyeId eye_id() const = 0;
    virtual bool next_active() const = 0;  // NEXT is the tracker

    // ---- Smart Calib ----

    // In effect now: empty when what is stored was made on another model
    virtual smartcal::Calibration smart_calibration() const = 0;
    // The three setters take effect on the next frame and are written to the configuration as made on the running model,
    // which drops parts made on another one. They do not save: call ConfigStore::save after the last one
    virtual void set_gaze_fit(const smartcal::Transform& fit) = 0;  // for the gaze space of the running model
    virtual void set_lid_neutral(double lid) = 0;
    virtual void set_brow_neutral(double brow) = 0;
    // Removes all of it, stored and in effect. Does not save
    virtual void clear_smart_calibration() = 0;

    // Recording the raw gaze. start_trace drops an earlier trace; stop_trace returns the whole trace, empty when none ran
    virtual void start_trace() = 0;
    virtual std::vector<TraceFrame> stop_trace() = 0;
    // The frames so far with start <= time <= end
    virtual std::vector<TraceFrame> trace(double start = -std::numeric_limits<double>::infinity(),
                                          double end = std::numeric_limits<double>::infinity()) const = 0;
    virtual std::size_t trace_size() const = 0;

    // ---- Classic ellipse calibration driven by the overlay ----

    virtual void clear_ellipse_samples() = 0;
    // While on, each tracked frame adds a sample (not during an on-screen calibration). The old calibration stays in use
    virtual void set_ellipse_sampling(bool on) = 0;
    virtual std::size_t ellipse_samples() const = 0;
    // Fits the samples, grows the axes by the scales, puts the result to use and saves the configuration (file write).
    // False with fewer than 2 samples: nothing changed. Throws what ConfigStore::save throws
    virtual bool fit_ellipse(double scale_sideways, double scale_vertical) = 0;

    // Ends an on-screen calibration without a fit
    virtual void stop_calibration() = 0;
};

}  // namespace etvr
