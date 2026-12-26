#include "trackers/ransac.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "core/log.hpp"
#include "trackers/img_utils.hpp"

namespace etvr {
namespace {

const log::Logger logger("ransac");

constexpr double kMinCropRadius = 20;
constexpr int kTerms = 5;

// The terms of the ellipse equation at a point, in the order of p
std::array<double, kTerms> terms(const cv::Point& point) {
    const double x = point.x;
    const double y = point.y;
    return {x * y, y * y, x, y, 1.0};
}

// Solves a * p = b in place, by elimination with partial pivoting. False when a is singular
bool solve(std::array<std::array<double, kTerms>, kTerms>& a, std::array<double, kTerms>& b) {
    for (int col = 0; col < kTerms; ++col) {
        int pivot = col;
        for (int row = col + 1; row < kTerms; ++row) {
            if (std::abs(a[row][col]) > std::abs(a[pivot][col])) pivot = row;
        }
        if (a[pivot][col] == 0.0) return false;
        std::swap(a[pivot], a[col]);
        std::swap(b[pivot], b[col]);
        for (int row = col + 1; row < kTerms; ++row) {
            const double factor = a[row][col] / a[col][col];
            for (int k = col + 1; k < kTerms; ++k) a[row][k] -= factor * a[col][k];
            b[row] -= factor * b[col];
        }
    }
    for (int row = kTerms - 1; row >= 0; --row) {
        for (int k = row + 1; k < kTerms; ++k) b[row] -= a[row][k] * b[k];
        b[row] /= a[row][row];
    }
    return true;
}

// The least squares fit of -x^2 = b*x*y + c*y^2 + d*x + e*y + f over a draw. Empty when it is singular
std::optional<std::array<double, kTerms>> fit_draw(std::span<const cv::Point> points, const std::array<int, kRansacSamples>& draw) {
    std::array<std::array<double, kTerms>, kTerms> a{};
    std::array<double, kTerms> p{};
    for (const int index : draw) {
        const cv::Point& point = points[static_cast<size_t>(index)];
        const std::array<double, kTerms> t = terms(point);
        const double target = -static_cast<double>(point.x) * point.x;
        for (int i = 0; i < kTerms; ++i) {
            for (int j = 0; j < kTerms; ++j) a[i][j] += t[i] * t[j];
            p[i] += t[i] * target;
        }
    }
    if (!solve(a, p)) return std::nullopt;
    return p;
}

int count_inliers(std::span<const cv::Point> points, const std::array<double, kTerms>& p) {
    int count = 0;
    for (const cv::Point& point : points) {
        const double x = point.x;
        const double y = point.y;
        const double off = x * x + p[0] * x * y + p[1] * y * y + p[2] * x + p[3] * y + p[4];
        count += std::abs(off) < kRansacOffset;
    }
    return count;
}

}  // namespace

void PupilBlur::run(const cv::Mat& image, cv::Mat& to) {
    constexpr int kReach = 4;
    constexpr uint32_t kWeights[] = {30, 29, 29, 28, 27};  // from the middle outwards, of 256
    const int width = image.cols;
    cv::copyMakeBorder(image, padded_, kReach, kReach, kReach, kReach, cv::BORDER_REFLECT_101 | cv::BORDER_ISOLATED);
    rows_.resize(static_cast<size_t>(width) * padded_.rows);
    for (int y = 0; y < padded_.rows; ++y) {
        const uint8_t* from = padded_.ptr(y);
        uint16_t* sum = rows_.data() + static_cast<size_t>(width) * y;
        for (int x = 0; x < width; ++x) {
            sum[x] = static_cast<uint16_t>(kWeights[4] * (from[x] + from[x + 8]) + kWeights[3] * (from[x + 1] + from[x + 7]) +
                                           kWeights[2] * (from[x + 2] + from[x + 6]) + kWeights[1] * (from[x + 3] + from[x + 5]) +
                                           kWeights[0] * from[x + 4]);
        }
    }
    to.create(image.size(), CV_8U);
    for (int y = 0; y < image.rows; ++y) {
        std::array<const uint16_t*, 2 * kReach + 1> r;
        for (int i = 0; i < 2 * kReach + 1; ++i) r[i] = rows_.data() + static_cast<size_t>(width) * (y + i);
        uint8_t* out = to.ptr(y);
        for (int x = 0; x < width; ++x) {
            const uint32_t sum = kWeights[4] * (uint32_t{r[0][x]} + r[8][x]) + kWeights[3] * (uint32_t{r[1][x]} + r[7][x]) +
                                 kWeights[2] * (uint32_t{r[2][x]} + r[6][x]) + kWeights[1] * (uint32_t{r[3][x]} + r[5][x]) +
                                 kWeights[0] * r[4][x];
            out[x] = static_cast<uint8_t>((sum + 32768) >> 16);
        }
    }
}

std::optional<RotatedEllipse> fit_rotated_ellipse(const std::array<double, 5>& p) {
    const auto [b, c, d, e, f] = p;  // a is 1
    const double cxy = b * b - 4 * c;
    if (!std::isfinite(cxy) || cxy >= 0) return std::nullopt;
    const double theta = 0.5 * std::atan2(b, 1.0 - c);
    const double sin = std::sin(theta);
    const double cos = std::cos(theta);
    const double sin2 = sin * sin;
    const double cos2 = cos * cos;
    const double cross = b * cos * sin;

    const double cx = (2 * c * d - b * e) / cxy;
    const double cy = (2 * e - b * d) / cxy;
    const double cu = cx * cx + b * cx * cy + c * cy * cy - f;
    const double along = cos2 + cross + c * sin2;
    const double across = sin2 - cross + c * cos2;
    if (!(cu > 1) || !(along > 0) || !(across > 0)) return std::nullopt;
    const RotatedEllipse ellipse{cx, cy, std::sqrt(cu / along), std::sqrt(cu / across), theta};
    for (const double v : {ellipse.cx, ellipse.cy, ellipse.w, ellipse.h, ellipse.theta}) {
        if (!std::isfinite(v)) return std::nullopt;
    }
    return ellipse;
}

std::optional<RotatedEllipse> fit_rotated_ellipse_samples(std::span<const cv::Point> points,
                                                          std::span<const std::array<int, kRansacSamples>> draws) {
    std::array<double, kTerms> best{};
    int best_count = -1;
    for (const auto& draw : draws) {
        const auto p = fit_draw(points, draw);
        if (!p) return std::nullopt;
        const int count = count_inliers(points, *p);
        if (count > best_count) {
            best_count = count;
            best = *p;
        }
    }
    if (best_count < 0) return std::nullopt;
    return fit_rotated_ellipse(best);
}

std::optional<RotatedEllipse> fit_rotated_ellipse_ransac(std::span<const cv::Point> points, std::mt19937& rng) {
    if (points.size() < static_cast<size_t>(kRansacSamples)) return std::nullopt;
    const int count = static_cast<int>(points.size());
    cv::AutoBuffer<int, 512> order(points.size());
    std::iota(order.data(), order.data() + count, 0);
    std::array<std::array<int, kRansacSamples>, kRansacIterations> draws;
    for (auto& draw : draws) {
        // The start of a shuffle. It may go on from the last draw's order
        for (int i = 0; i < kRansacSamples; ++i) {
            std::swap(order[i], order[std::uniform_int_distribution<int>(i, count - 1)(rng)]);
            draw[static_cast<size_t>(i)] = order[i];
        }
    }
    return fit_rotated_ellipse_samples(points, draws);
}

RansacTracker::RansacTracker(unsigned seed) : rng_(seed), kernel_(cv::getStructuringElement(cv::MORPH_ELLIPSE, {3, 3})) {}

std::optional<RotatedEllipse> RansacTracker::fit(const cv::Mat& image, int thresh_add, cv::Mat& threshold) {
    blur_.run(image, blurred_);
    // The right offset depends on the hardware, IR brightness, camera position and lens
    double darkest = 0;
    cv::minMaxLoc(blurred_, &darkest);
    cv::threshold(blurred_, threshold, darkest + thresh_add, 255, cv::THRESH_BINARY);
    cv::morphologyEx(threshold, pupil_mask_, cv::MORPH_OPEN, kernel_);
    cv::morphologyEx(pupil_mask_, pupil_mask_, cv::MORPH_CLOSE, kernel_);
    cv::bitwise_not(pupil_mask_, pupil_mask_);

    cv::findContours(pupil_mask_, contours_, cv::RETR_TREE, cv::CHAIN_APPROX_NONE);
    largest_hull_.clear();
    double largest = -1.0;
    for (const std::vector<cv::Point>& contour : contours_) {
        // Its box bounds the hull's area: most specks need no hull
        if (cv::boundingRect(contour).area() <= largest) continue;
        cv::convexHull(contour, hull_, false);
        const double area = cv::contourArea(hull_);
        if (area > largest) {
            largest = area;
            std::swap(hull_, largest_hull_);
        }
    }
    if (largest_hull_.empty()) {
        logger.debug("RANSAC ellipse fit failed: No contours found");
        return std::nullopt;
    }
    const auto ellipse = fit_rotated_ellipse_ransac(largest_hull_, rng_);
    if (!ellipse) logger.debug("RANSAC ellipse fit failed: RANSAC fit returned no data");
    return ellipse;
}

RansacResult RansacTracker::track(const cv::Mat& clean, const cv::Mat& shown, cv::Point2d previous, int thresh_add) {
    if (clean.empty()) {
        logger.warning("RANSAC frame is empty");
        return {false, previous.x, previous.y, 0, 0, shown.clone()};
    }
    RansacResult result{false, previous.x, previous.y, 0, 0, {}};
    if (const auto ellipse = fit(clean, thresh_add, result.threshold)) {
        result = {true, ellipse->cx, ellipse->cy, ellipse->w, ellipse->h, std::move(result.threshold)};
    }
    if (result.threshold.size() != shown.size()) cv::resize(result.threshold, result.threshold, shown.size());
    return result;
}

RansacResult RansacTracker::track_around(const cv::Mat& clean, const cv::Mat& shown, cv::Point2d estimate, double radius,
                                         int thresh_add) {
    const double reach = std::max(kMinCropRadius, radius);
    const cv::Point2d corner(estimate.x - reach, estimate.y - reach);
    const cv::Mat area = safe_crop(clean, static_cast<int>(corner.x), static_cast<int>(corner.y), static_cast<int>(estimate.x + reach),
                                   static_cast<int>(estimate.y + reach), true);
    if (area.empty()) {
        logger.warning("RANSAC frame is empty");
        return {false, estimate.x, estimate.y, 0, 0, shown.clone()};
    }
    RansacResult result{true, estimate.x, estimate.y, 0, 0, {}};
    if (const auto ellipse = fit(area, thresh_add, result.threshold)) {
        result.x = static_cast<int>(std::clamp(ellipse->cx + corner.x, 0.0, static_cast<double>(shown.cols)));
        result.y = static_cast<int>(std::clamp(ellipse->cy + corner.y, 0.0, static_cast<double>(shown.rows)));
        result.width = ellipse->w;
        result.height = ellipse->h;
    }
    if (result.threshold.size() != shown.size()) cv::resize(result.threshold, result.threshold, shown.size());
    return result;
}

}  // namespace etvr
