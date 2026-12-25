#include "trackers/ahsf.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace etvr {
namespace {

constexpr double kRatioOuter = 1.4;  // width of the surround over the pupil's
constexpr double kInnerWeight = 1.5;
constexpr int kTargetWidth = 320;
constexpr int kTargetHeight = 240;
constexpr int kWidthMin = 31;
constexpr int kWidthMax = 120;
constexpr int kWidthStep = 2;
constexpr int kStep = 2;
constexpr double kFineExpand = 1.42;
constexpr double kMinBlobArea = 0.04;  // of the searched patch

// Reused between frames
struct Scratch {
    cv::Mat small, integral, mask, labels, stats, centroids;
    std::vector<int> split;
    const cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, {5, 5});
};
Scratch& scratch() {
    thread_local Scratch s;
    return s;
}

// The integral image with its even and its odd columns apart: a search that moves by 2 pixels reads neighbours
class SplitIntegral {
public:
    SplitIntegral(const cv::Mat& image, Scratch& s) : half_(static_cast<size_t>(image.cols) / 2 + 1) {
        cv::integral(image, s.integral, CV_32S);
        s.split.resize(static_cast<size_t>(s.integral.rows) * 2 * half_);
        for (int y = 0; y < s.integral.rows; ++y) {
            const int* from = s.integral.ptr<int>(y);
            int* even = s.split.data() + static_cast<size_t>(y) * 2 * half_;
            int* odd = even + half_;
            for (int x = 0; x < s.integral.cols; ++x) (x % 2 == 0 ? even : odd)[x / 2] = from[x];
        }
        data_ = s.split.data();
    }
    // at(x, y)[k] is the integral at (x + 2k, y)
    const int* at(int x, int y) const {
        return data_ + (static_cast<size_t>(y) * 2 + static_cast<size_t>(x % 2)) * half_ + static_cast<size_t>(x / 2);
    }

private:
    size_t half_;
    const int* data_ = nullptr;
};

// The sums of a row of boxes, 2 pixels apart
struct BoxRow {
    const int *top_left, *top_right, *bottom_left, *bottom_right;
    BoxRow(const SplitIntegral& ii, int x, int y, int x2, int y2)
        : top_left(ii.at(x, y)), top_right(ii.at(x2, y)), bottom_left(ii.at(x, y2)), bottom_right(ii.at(x2, y2)) {}
    int sum(int k) const { return bottom_right[k] - top_right[k] - bottom_left[k] + top_left[k]; }
};

// Whether any of the responses is above limit. Single precision: a yes needs a second look, the limit a margin
bool any_above(const BoxRow& inner, const BoxRow& outer, int count, int inner_area, int outer_area, float limit) {
    const float per_ring_pixel = 1.0f / static_cast<float>(outer_area);
    const float per_inner_pixel = static_cast<float>(kInnerWeight) / static_cast<float>(inner_area);
    int found = 0;
    for (int k = 0; k < count; ++k) {
        const int in = inner.sum(k);
        const int ring = outer.sum(k) - in;
        found |= static_cast<int>(static_cast<float>(ring) * per_ring_pixel - static_cast<float>(in) * per_inner_pixel > limit);
    }
    return found != 0;
}

int scale_up(int value, double scale) { return static_cast<int>(std::nearbyint(value * scale)); }
cv::Rect scale_up(const cv::Rect& r, double scale) {
    return {scale_up(r.x, scale), scale_up(r.y, scale), scale_up(r.width, scale), scale_up(r.height, scale)};
}

void draw(cv::Mat& image, const cv::Rect& r, double shade) {
    if (r.width > 0 && r.height > 0) cv::rectangle(image, {r.x, r.y}, {r.x + r.width, r.y + r.height}, cv::Scalar(shade), 1);
}

}  // namespace

HaarCoarse haar_coarse_search(const cv::Mat& image) {
    const int margin = image.rows / 10 / 2;
    const int area_width = image.cols - 2 * margin;
    const int area_height = image.rows - 2 * margin;

    HaarCoarse best;
    if (std::min(area_width, area_height) < kWidthMin) return best;
    const SplitIntegral ii(image, scratch());
    double best_response = -1e9;

    for (int width = kWidthMin; width <= std::min({kWidthMax, area_width, area_height}); width += kWidthStep) {
        const int size = static_cast<int>(width * kRatioOuter);  // of the surround
        const int inner_area = width * width;
        const int columns = (area_width - width) / kStep + 1;
        const auto surround_start = [&](int pupil) { return std::max(0, static_cast<int>(pupil + width / 2 - size / 2.0)); };

        // The surround moves along with the pupil from column first to last; before it is held at the left edge, after it is
        // cut off by the right one
        int first = 0;
        while (first < columns && margin + first * kStep + width / 2 - size / 2.0 < 0) ++first;
        int last = columns;
        while (last > first && surround_start(margin + (last - 1) * kStep) + size > image.cols) --last;

        for (int y = margin; y <= margin + area_height - width; y += kStep) {
            const int outer_y = surround_start(y);
            const int outer_height = std::min(outer_y + size, image.rows) - outer_y;
            const BoxRow inner(ii, margin, y, margin + width, y + width);

            const auto consider = [&](int k) {
                const int inner_sum = inner.sum(k);
                const double mu_inner = static_cast<double>(inner_sum) / inner_area;
                if (255 - kInnerWeight * mu_inner < best_response) return;  // not even with a white surround
                const int x = margin + k * kStep;
                const int outer_x = surround_start(x);
                const int outer_width = std::min(outer_x + size, image.cols) - outer_x;
                const int ring_sum = BoxRow(ii, outer_x, outer_y, outer_x + outer_width, outer_y + outer_height).sum(0) - inner_sum;
                const double mu_outer = static_cast<double>(ring_sum) / (outer_width * outer_height - inner_area);
                const double response = mu_outer - kInnerWeight * mu_inner;
                // The first best one of a size, column by column
                if (response > best_response || (response == best_response && width == best.pupil.width && x < best.pupil.x)) {
                    best_response = response;
                    best = {{x, y, width, width}, {outer_x, outer_y, outer_width, outer_height}, mu_inner};
                }
            };

            for (int k = 0; k < first; ++k) consider(k);
            if (last > first) {
                const int x = margin + first * kStep;
                const int outer_x = surround_start(x);
                const BoxRow moving_inner(ii, x, y, x + width, y + width);
                const BoxRow moving_outer(ii, outer_x, outer_y, outer_x + size, outer_y + outer_height);
                const auto limit = static_cast<float>(best_response - 0.01);
                if (any_above(moving_inner, moving_outer, last - first, inner_area, size * outer_height - inner_area, limit)) {
                    for (int k = first; k < last; ++k) consider(k);
                }
            }
            for (int k = last; k < columns; ++k) consider(k);
        }
    }
    return best;
}

HaarFine haar_fine_search(const cv::Mat& image, const HaarCoarse& coarse) {
    const cv::Rect& pupil = coarse.pupil;
    const HaarFine unchanged{pupil, {pupil.x + pupil.width / 2.0, pupil.y + pupil.height / 2.0}};

    int width = static_cast<int>(pupil.width * kFineExpand);
    int height = static_cast<int>(pupil.height * kFineExpand);
    const int left = std::max(0, pupil.x + pupil.width / 2 - width / 2);
    const int top = std::max(0, pupil.y + pupil.height / 2 - height / 2);
    width = std::min(left + width, image.cols) - left;
    height = std::min(top + height, image.rows) - top;
    if (width <= 0 || height <= 0) return unchanged;
    const cv::Mat patch = image(cv::Rect(left, top, width, height));

    Scratch& s = scratch();
    cv::threshold(patch, s.mask, static_cast<int>(coarse.mu_inner), 255, cv::THRESH_BINARY_INV);
    cv::dilate(s.mask, s.mask, s.kernel);
    const int count = cv::connectedComponentsWithStats(s.mask, s.labels, s.stats, s.centroids);
    if (count <= 1) return unchanged;

    // Only the large blobs count, or the largest when all are small
    const auto area = [&](int label) { return s.stats.at<int>(label, cv::CC_STAT_AREA); };
    const double min_area = kMinBlobArea * (static_cast<double>(width) * height);
    int largest = 1;
    for (int label = 2; label < count; ++label) {
        if (area(label) > area(largest)) largest = label;
    }
    const bool all_small = !(area(largest) > min_area);
    const auto counts = [&](int label) { return all_small ? label == largest : area(label) > min_area; };

    // The one in the middle of the patch, else the one with the darkest centre
    int chosen = s.labels.at<int>(height / 2, width / 2);
    if (chosen == 0 || !counts(chosen)) {
        int darkest = 255;
        for (int label = 1; label < count; ++label) {
            if (!counts(label)) continue;
            const double* centre = s.centroids.ptr<double>(label);
            const int value = patch.at<uchar>(static_cast<int>(centre[1]), static_cast<int>(centre[0]));
            if (value < darkest) {
                darkest = value;
                chosen = label;
            }
        }
    }
    const int* box = s.stats.ptr<int>(chosen);
    const cv::Rect found(left + box[cv::CC_STAT_LEFT], top + box[cv::CC_STAT_TOP], box[cv::CC_STAT_WIDTH], box[cv::CC_STAT_HEIGHT]);
    return {found, {found.x + found.width / 2.0, found.y + found.height / 2.0}};
}

HaarDetection detect_pupil_haar(const cv::Mat& gray) {
    if (gray.type() != CV_8UC1 || gray.empty()) throw std::invalid_argument("AHSF: the picture must have one 8-bit channel");
    const double scale =
        std::max({static_cast<double>(gray.cols) / kTargetWidth, static_cast<double>(gray.rows) / kTargetHeight, 1.0});
    cv::Mat image = gray;
    if (scale > 1.0) {
        const cv::Size size(static_cast<int>(std::nearbyint(gray.cols / scale)), static_cast<int>(std::nearbyint(gray.rows / scale)));
        cv::resize(gray, scratch().small, size, 0, 0, cv::INTER_AREA);
        image = scratch().small;
    }

    const HaarCoarse coarse = haar_coarse_search(image);
    const HaarFine fine = haar_fine_search(image, coarse);
    const cv::Rect pupil = scale_up(fine.pupil, scale);

    HaarDetection result{gray.clone(), fine.center.x * scale, fine.center.y * scale, (pupil.width + pupil.height) / 4.0};
    draw(result.preview, scale_up(coarse.pupil, scale), 150);
    draw(result.preview, scale_up(coarse.outer, scale), 226);
    draw(result.preview, pupil, 76);
    const cv::Point centre(static_cast<int>(std::nearbyint(result.x)), static_cast<int>(std::nearbyint(result.y)));
    cv::circle(result.preview, centre, 3, cv::Scalar(76), cv::FILLED);
    return result;
}

}  // namespace etvr
