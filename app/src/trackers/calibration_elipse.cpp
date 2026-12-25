#include "trackers/calibration_elipse.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("calibration_elipse");

constexpr double kStdDevs = 2.5;
constexpr double kScale = 0.80;       // of the radii that reads as 1
constexpr double kMinRadius = 1e-12;  // an eye that held still

struct Spread {
    double mean;
    double std_dev;
};
Spread spread(const std::vector<double>& values) {
    const auto count = static_cast<double>(values.size());
    const double mean = std::accumulate(values.begin(), values.end(), 0.0) / count;
    double squares = 0;
    for (const double v : values) squares += (v - mean) * (v - mean);
    return {mean, std::sqrt(squares / count)};
}

}  // namespace

void CalibrationEllipse::add_sample(double x, double y) {
    xs_.push_back(x);
    ys_.push_back(y);
    fitted_ = false;
}

void CalibrationEllipse::clear_samples() {
    xs_.clear();
    ys_.clear();
    fitted_ = false;
}

bool CalibrationEllipse::fit_ellipse() {
    if (xs_.size() < 2) {
        logger.warning("Need >= 2 samples to fit the calibration ellipse.");
        fitted_ = false;
        return false;
    }
    const Spread x = spread(xs_);
    const Spread y = spread(ys_);
    center_ = {x.mean, y.mean};
    axes_ = {std::max(x.std_dev * kStdDevs, kMinRadius), std::max(y.std_dev * kStdDevs, kMinRadius)};
    fitted_ = true;
    return true;
}

bool CalibrationEllipse::init_from_save(std::span<const double> axes) {
    if (axes.size() != 2) {
        logger.error("Invalid calibration axes shape: ({},).", axes.size());
        return false;
    }
    if ((axes[0] == 0 && axes[1] == 0) || std::isnan(axes[0]) || std::isnan(axes[1])) {
        logger.error("Saved calibration data contains zero or NaN values.");
        return false;
    }
    axes_ = {axes[0], axes[1]};
    fitted_ = true;
    return true;
}

void CalibrationEllipse::scale_axes(double x, double y) {
    if (!axes_) return;
    (*axes_)[0] *= x;
    (*axes_)[1] *= y;
}

cv::Point2d CalibrationEllipse::normalize(cv::Point2d pupil, std::optional<cv::Point2d> target, bool clip) const {
    const auto usable = [](double radius) { return std::isfinite(radius) && radius > 0; };
    if (!fitted_ || !axes_ || !usable((*axes_)[0]) || !usable((*axes_)[1])) return {0, 0};
    if (!target) target = center_;
    if (!target) return {0, 0};
    // Image x grows to the right and y down, gaze x to the left and y up
    cv::Point2d gaze(-(pupil.x - target->x) / ((*axes_)[0] * kScale), -(pupil.y - target->y) / ((*axes_)[1] * kScale));
    if (clip) gaze = {std::clamp(gaze.x, -1.0, 1.0), std::clamp(gaze.y, -1.0, 1.0)};
    return gaze;
}

}  // namespace etvr
