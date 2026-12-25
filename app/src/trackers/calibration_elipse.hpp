// The pixel trackers' gaze calibration: an axis-aligned ellipse around the pupil positions seen (utils/calibration_elipse.py)
#pragma once
#include <array>
#include <optional>
#include <span>
#include <vector>

#include <opencv2/core.hpp>

namespace etvr {

// Not thread-safe
class CalibrationEllipse {
public:
    // Undoes the fit until the next fit_ellipse() or init_from_save()
    void add_sample(double x, double y);
    void clear_samples();  // also undoes the fit
    size_t sample_count() const { return xs_.size(); }

    // Centre and radii (2.5 standard deviations) of the samples. False with fewer than 2
    bool fit_ellipse();
    // Takes CameraConfig::calib_axes. False (logged) for anything but two radii that are not both 0 and not NaN.
    // Keeps the samples and the centre. Saved calib_evecs are not needed: the ellipse is never rotated
    bool init_from_save(std::span<const double> axes);

    bool fitted() const { return fitted_; }
    std::optional<cv::Point2d> center() const { return center_; }         // set by fit_ellipse only
    std::optional<std::array<double, 2>> axes() const { return axes_; }  // radii in pixels
    // Grows or shrinks the radii of a fit
    void scale_axes(double x, double y);

    // Gaze from a pupil position in pixels, -1..1 at 80% of the radii: x to the left, y up. target: where straight ahead is,
    // else the fitted centre. clip false: not limited to -1..1. (0, 0) without a usable fit
    cv::Point2d normalize(cv::Point2d pupil, std::optional<cv::Point2d> target = std::nullopt, bool clip = true) const;

private:
    std::vector<double> xs_;
    std::vector<double> ys_;
    bool fitted_ = false;
    std::optional<cv::Point2d> center_;
    std::optional<std::array<double, 2>> axes_;
};

}  // namespace etvr
