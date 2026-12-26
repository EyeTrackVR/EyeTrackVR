// RANSAC ellipse fit of the pupil (ransac.py), without pye3d's eyeball outline on the preview
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <vector>

#include <opencv2/core.hpp>

namespace etvr {

inline constexpr int kRansacIterations = 45;
inline constexpr int kRansacSamples = 10;
inline constexpr double kRansacOffset = 80.0;

struct RotatedEllipse {
    double cx = 0;
    double cy = 0;
    double w = 0;  // semi-axes
    double h = 0;
    double theta = 0;  // radians
};

// The ellipse x^2 + b*x*y + c*y^2 + d*x + e*y + f = 0 for p = {b, c, d, e, f}. Empty when it is not a real ellipse
std::optional<RotatedEllipse> fit_rotated_ellipse(const std::array<double, 5>& p);
// The best fit over the given draws, each naming kRansacSamples of the points. Empty when any draw is singular, as in numpy
std::optional<RotatedEllipse> fit_rotated_ellipse_samples(std::span<const cv::Point> points,
                                                          std::span<const std::array<int, kRansacSamples>> draws);
// kRansacIterations random draws of distinct points. Empty with fewer than kRansacSamples points
std::optional<RotatedEllipse> fit_rotated_ellipse_ransac(std::span<const cv::Point> points, std::mt19937& rng);

// cv::GaussianBlur with 9 x 9 pixels and sigma 10 for CV_8UC1, to the bit, in a quarter of the time. A cut-out is blurred as a
// picture of its own (cv::BORDER_ISOLATED)
class PupilBlur {
public:
    void run(const cv::Mat& image, cv::Mat& to);

private:
    // Reused between frames
    cv::Mat padded_;
    std::vector<uint16_t> rows_;
};

struct RansacResult {
    bool ok = false;    // false: no pupil, x and y are the previous ones and the next enabled tracker should have a go
    double x = 0;       // pupil centre in pixels
    double y = 0;
    double width = 0;   // semi-axes of the ellipse in pixels, 0 without a fit
    double height = 0;
    cv::Mat threshold;  // the thresholded picture, at the size of shown
};

// One per eye, used on its tracking thread
class RansacTracker {
public:
    explicit RansacTracker(unsigned seed = std::random_device{}());

    // clean: the 8-bit picture to search, not changed. shown: the picture on display, only for the size and as the threshold
    // picture when clean is empty. previous: the last pupil centre. thresh_add: Settings::gui_thresh_add
    RansacResult track(const cv::Mat& clean, const cv::Mat& shown, cv::Point2d previous, int thresh_add);
    // AHRAC: searches only around an estimate from detect_pupil_haar. A failed fit gives the estimate itself, with ok set
    RansacResult track_around(const cv::Mat& clean, const cv::Mat& shown, cv::Point2d estimate, double radius, int thresh_add);

private:
    // The ellipse of the largest dark blob in image. threshold: gets the thresholded picture, not aliased by this
    std::optional<RotatedEllipse> fit(const cv::Mat& image, int thresh_add, cv::Mat& threshold);

    std::mt19937 rng_;
    const cv::Mat kernel_;
    // Reused between frames
    PupilBlur blur_;
    cv::Mat blurred_;
    cv::Mat pupil_mask_;
    std::vector<std::vector<cv::Point>> contours_;
    std::vector<cv::Point> hull_;
    std::vector<cv::Point> largest_hull_;
};

}  // namespace etvr
