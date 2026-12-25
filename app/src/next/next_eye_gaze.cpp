#include "next/next_eye_gaze.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace etvr {
namespace {

constexpr double kOffsetTauS = 0.3;
constexpr double kSquintReleaseTauS = 1.5;

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

double smoothstep(double edge0, double edge1, double x) {
    const double t = std::min(1.0, std::max(0.0, (x - edge0) / (edge1 - edge0)));
    return t * t * (3.0 - 2.0 * t);
}

}  // namespace

GazeMode gaze_mode_from_settings(const Settings& settings) {
    const auto found = std::find(kGazeModes.begin(), kGazeModes.end(), lower(settings.gui_NEXT_gaze_mode));
    return found == kGazeModes.end() ? GazeMode::Fused : static_cast<GazeMode>(found - kGazeModes.begin());
}

EyeId dominant_eye_from_settings(const Settings& settings) {
    return lower(settings.gui_NEXT_dominant_eye) == kDominantEyes[1] ? EyeId::Right : EyeId::Left;
}

cv::Point2d select_eye_gaze(const EyeGaze& gaze, EyeId eye, GazeMode mode, EyeId dominant) {
    const EyeId source = mode == GazeMode::Dominant ? dominant : eye;
    const size_t base = source == EyeId::Right ? 2 : 0;
    return {gaze[base], gaze[base + 1]};
}

double SquintYHold::apply(double y, double openness, double now) {
    const double trust = smoothstep(kSquintHoldBelow, kSquintTrustAbove, openness);
    const double dt = last_t_ ? std::max(0.0, now - *last_t_) : 0.0;
    last_t_ = now;
    if (!held_ || trust >= 1.0) {
        held_ = y;
        return y;
    }
    *held_ += (y - *held_) * (1.0 - std::exp(-dt / kSquintReleaseTauS));
    return *held_ + trust * (y - *held_);
}

EyeGaze PerEyeGaze::update(const EyeGaze& gaze, EyesValid valid, double lid_left, double lid_right, double now) {
    const cv::Vec2d left(gaze[0], gaze[1]), right(gaze[2], gaze[3]);
    const double dt = last_ts_ ? std::min(1.0, std::max(0.0, now - *last_ts_)) : 0.0;
    last_ts_ = now;
    if (!valid.left && !valid.right) {
        if (!last_) last_ = EyeGaze{};
        return *last_;
    }

    double trust_left = valid.left ? smoothstep(kLidClosed, kLidOpen, lid_left) : 0.0;
    double trust_right = valid.right ? smoothstep(kLidClosed, kLidOpen, lid_right) : 0.0;
    if (valid.left && valid.right && trust_left >= 1.0 && trust_right >= 1.0) {
        const cv::Vec2d diff = left - right;
        offset_ = offset_ ? *offset_ + (diff - *offset_) * (1.0 - std::exp(-dt / kOffsetTauS)) : diff;
    }
    if (const double top = std::max(trust_left, trust_right); top > 0.0) {
        trust_left /= top;
        trust_right /= top;
    } else {
        trust_left = valid.left ? 1.0 : 0.0;
        trust_right = valid.right ? 1.0 : 0.0;
    }
    const cv::Vec2d offset = offset_.value_or(cv::Vec2d(0.0, 0.0));
    const cv::Vec2d out_left = left * trust_left + (right + offset) * (1.0 - trust_left);
    const cv::Vec2d out_right = right * trust_right + (left - offset) * (1.0 - trust_right);
    const auto stored = [](double v) { return static_cast<float>(std::clamp(v, -1.0, 1.0)); };
    last_ = EyeGaze{stored(out_left[0]), stored(out_left[1]), stored(out_right[0]), stored(out_right[1])};
    return *last_;
}

}  // namespace etvr
