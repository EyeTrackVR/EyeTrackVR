// The gaze smoother of the shared NEXT model: still eyes are steadied, moves pass at once, blinks hold (next_smooth.py)
// Not thread-safe: each belongs to one filter. t is now_s(), dt seconds
#pragma once
#include <array>
#include <cstddef>
#include <optional>
#include <utility>

#include <opencv2/core.hpp>

namespace etvr {

// tau: seconds to follow a still eye. A move up to d0 counts as noise, from d1 on as real
struct SnapBand {
    double tau = 0.0;
    double d0 = 0.0;
    double d1 = 0.0;
};
inline constexpr SnapBand kGazeBand{0.08, 0.02, 0.05};
inline constexpr double kGazeLead = 0.8;

// One channel (leave the second value 0) or one x, y pair
class Snap {
public:
    explicit Snap(SnapBand band, double lead = 0.0) : band_(band), lead_(lead) {}

    // trust: 1 follow, 0 hold
    cv::Vec2d operator()(double t, cv::Vec2d x, double dt, double trust = 1.0);
    const std::optional<cv::Vec2d>& value() const { return value_; }  // nullopt before the first sample
    void set_band(SnapBand band) { band_ = band; }  // keeps the state

private:
    void record(double t, cv::Vec2d x) { history_[recorded_++ % history_.size()] = {t, x}; }

    SnapBand band_;
    double lead_;
    std::optional<cv::Vec2d> value_;
    cv::Vec2d velocity_{0.0, 0.0};
    std::array<std::pair<double, cv::Vec2d>, 8> history_{};  // the newest samples, in any order
    size_t recorded_ = 0;                                    // since the last hold; the next one goes to recorded_ % 8
    double moved_at_ = -1e9;
};

// 0 while an eye blinks, 1 otherwise
class BlinkGate {
public:
    double operator()(double t, double lid, double dt);

private:
    std::optional<double> lid_;
    double ref_ = 0.0;  // the usual open lid
    bool held_ = false;
    std::optional<double> still_since_;
};

class Smoother {
public:
    Smoother();

    // raw: the 12 outputs of NextOutputs with y up, left and right as if both were there. Returns the same layout.
    // gaze_only leaves everything but the fused gaze (6, 7) at its last value
    std::array<float, 12> operator()(double t, const std::array<double, 12>& raw, bool valid_left = true, bool valid_right = true,
                                     bool gaze_only = false);

    void set_gaze_band(SnapBand band);
    // Of the last call: 0 or 1 per eye (left, right), and its time step
    std::array<double, 2> trust() const { return trust_; }
    double dt() const { return dt_; }

private:
    enum class Source { None, Both, Left, Right };

    std::array<Snap, 6> expressions_;                         // brow, lid, squeeze of the left eye, then of the right
    Snap both_{kGazeBand, kGazeLead}, left_{kGazeBand, kGazeLead}, right_{kGazeBand, kGazeLead};
    std::array<BlinkGate, 2> gates_;
    std::optional<double> t_;
    std::array<double, 12> out_{};
    std::array<double, 2> trust_{1.0, 1.0};
    std::array<cv::Vec2d, 2> offsets_{};  // fused minus the eye's own gaze
    cv::Vec2d bump_{0.0, 0.0};            // keeps the output in place when the source changes
    Source source_ = Source::None;
    double source_since_ = 0.0;
    std::array<std::optional<double>, 2> shut_since_;
    double dt_ = 1.0 / 60.0;
};

}  // namespace etvr
