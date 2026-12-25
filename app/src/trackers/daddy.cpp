#include "trackers/daddy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <stdexcept>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "trackers/one_euro_filter.hpp"

namespace etvr {
namespace {

const log::Logger logger("daddy");

constexpr int kKernelSize = 7;
constexpr const char* kModelFile = "assets/models/daddy230210.onnx";
constexpr int kLandmarks = 11;  // 0..5 the eye's outline, 6, then 7..10 around the pupil
constexpr int kFirstPupilLandmark = 7;
#if defined(__APPLE__)
constexpr bool kAccelerated = true;
#else
constexpr bool kAccelerated = false;
#endif

// Moves the peak at (px, py) to the top of a parabola through its neighbours (https://github.com/ilovepose/DarkPose).
// around: the blurred heatmap up to kReach pixels around the peak. Only the pixels it needs are turned into the logarithm
constexpr int kReach = 2;
constexpr float kLowest = 1e-10f;
cv::Point2f taylor(const cv::Mat& around, float scale, int px, int py) {
    const auto hm = [&](int dx, int dy) { return std::log(std::max(around.at<float>(kReach + dy, kReach + dx) * scale, kLowest)); };
    const cv::Point2f peak(static_cast<float>(px), static_cast<float>(py));
    const float centre = hm(0, 0);
    const float dx = 0.5f * (hm(1, 0) - hm(-1, 0));
    const float dy = 0.5f * (hm(0, 1) - hm(0, -1));
    const float dxx = 0.25f * (hm(2, 0) - 2 * centre + hm(-2, 0));
    const float dxy = 0.25f * (hm(1, 1) - hm(1, -1) - hm(-1, 1) + hm(-1, -1));
    const float dyy = 0.25f * (hm(0, 2) - 2 * centre + hm(0, -2));
    const float det = dxx * dyy - dxy * dxy;
    if (det == 0) return peak;
    return {peak.x - (dyy * dx - dxy * dy) / det, peak.y - (dxx * dy - dxy * dx) / det};
}

std::unique_ptr<OnnxSession> open_session(const OnnxSessionFactory& factory, bool on_gpu) {
    return factory(paths::resource(kModelFile), daddy_options(), on_gpu, "DADDY", logger);
}

}  // namespace

OnnxOptions daddy_options() {
    OnnxOptions options;
    options.exact_from = 15.0;  // the first filter, up to 42, which takes the differences between pixels. The others don't show
    return options;
}

std::vector<HeatmapPeak> get_max_preds(const std::vector<cv::Mat>& heatmaps) {
    std::vector<HeatmapPeak> peaks;
    peaks.reserve(heatmaps.size());
    for (const cv::Mat& heatmap : heatmaps) {
        double highest = 0;
        cv::Point at;
        cv::minMaxLoc(heatmap, nullptr, &highest, nullptr, &at);
        if (!(highest > 0)) at = {0, 0};
        peaks.push_back({static_cast<double>(at.x), static_cast<double>(at.y), static_cast<float>(highest)});
    }
    return peaks;
}

std::vector<HeatmapPeak> get_final_preds(const std::vector<cv::Mat>& heatmaps, cv::Size2d image_size) {
    std::vector<HeatmapPeak> peaks = get_max_preds(heatmaps);
    const cv::Size kernel(kKernelSize, kKernelSize);
    cv::Mat around, blurred;
    for (size_t i = 0; i < peaks.size(); ++i) {
        const cv::Mat& heatmap = heatmaps[i];
        const int px = static_cast<int>(peaks[i].x);
        const int py = static_cast<int>(peaks[i].y);
        cv::Point2f point(static_cast<float>(px), static_cast<float>(py));
        if (kReach <= px && px < heatmap.cols - kReach && kReach <= py && py < heatmap.rows - kReach) {
            // The filter also reads the heatmap around this part
            const cv::Rect part(px - kReach, py - kReach, 2 * kReach + 1, 2 * kReach + 1);
            cv::GaussianBlur(heatmap(part), around, kernel, 0, 0, cv::BORDER_CONSTANT);
            // The heatmap keeps its maximum when it is blurred. That factor falls out of the parabola, except for pixels
            // that are too low
            float scale = 1.0f;
            if (*std::min_element(around.begin<float>(), around.end<float>()) <= kLowest) {
                cv::GaussianBlur(heatmap, blurred, kernel, 0, 0, cv::BORDER_CONSTANT);
                const float highest = *std::max_element(blurred.begin<float>(), blurred.end<float>());
                if (highest != 0) scale = peaks[i].score / highest;
            }
            point = taylor(around, scale, px, py);
        }
        peaks[i].x = point.x / static_cast<float>(kDaddyHeatmapSize) * image_size.width;
        peaks[i].y = point.y / static_cast<float>(kDaddyHeatmapSize) * image_size.height;
    }
    return peaks;
}

struct DaddyTracker::Impl {
    OnnxSessionFactory factory;
    bool on_gpu;
    std::unique_ptr<OnnxSession> session;
    std::function<double()> clock;
    OneEuroFilter filter;

    // Reused between frames
    cv::Mat resized;
    std::vector<float> input = std::vector<float>(kDaddyInputSize * kDaddyInputSize);
    TensorView view{TensorType::Float32, input.data(), {1, 1, kDaddyInputSize, kDaddyInputSize}};
    std::vector<Tensor> outputs;
};

DaddyTracker::DaddyTracker(const OnnxSessionFactory& factory, std::function<double()> clock, bool use_gpu) {
    const bool on_gpu = use_gpu && kAccelerated;
    auto session = open_session(factory, on_gpu);
    OneEuroOptions options;
    options.min_cutoff = 0.0004;
    options.beta = 0.9;
    OneEuroFilter filter(std::vector<double>(kLandmarks * 2, 0.0), options, clock());
    impl_.reset(new Impl{factory, on_gpu, std::move(session), std::move(clock), std::move(filter)});
}

DaddyTracker::~DaddyTracker() = default;

void DaddyTracker::use_gpu(bool wanted) {
    Impl& self = *impl_;
    wanted = wanted && kAccelerated;
    if (wanted == self.on_gpu) return;
    self.on_gpu = wanted;  // first: when the new one fails, the old one goes on
    self.session = open_session(self.factory, wanted);
}

cv::Point DaddyTracker::run(cv::Mat& gray) {
    Impl& self = *impl_;
    cv::resize(gray, self.resized, {kDaddyInputSize, kDaddyInputSize});
    const uint8_t* pixels = self.resized.ptr<uint8_t>();
    for (size_t i = 0; i < self.input.size(); ++i) self.input[i] = static_cast<float>(pixels[i]) / 255.0f;
    self.session->run(self.view, self.outputs);

    constexpr size_t kMapPixels = kDaddyHeatmapSize * kDaddyHeatmapSize;
    if (self.outputs.empty() || self.outputs[0].data.size() < kLandmarks * kMapPixels) {
        throw std::runtime_error("DADDY: unexpected model output");
    }
    std::vector<cv::Mat> heatmaps;
    heatmaps.reserve(kLandmarks);
    for (int i = 0; i < kLandmarks; ++i) {
        heatmaps.emplace_back(kDaddyHeatmapSize, kDaddyHeatmapSize, CV_32F, self.outputs[0].data.data() + i * kMapPixels);
    }

    std::array<double, kLandmarks * 2> points;
    const std::vector<HeatmapPeak> peaks = get_final_preds(heatmaps, gray.size());
    for (size_t i = 0; i < peaks.size(); ++i) {
        // One bad value would stay in the filter for good
        if (!std::isfinite(peaks[i].x) || !std::isfinite(peaks[i].y)) throw std::runtime_error("DADDY: the model gave no position");
        points[i * 2] = peaks[i].x;
        points[i * 2 + 1] = peaks[i].y;
    }
    self.filter.filter(points, self.clock());

    double pupil_x = 0;
    double pupil_y = 0;
    for (int i = 0; i < kLandmarks; ++i) {
        if (i >= kFirstPupilLandmark) {
            pupil_x += points[i * 2];
            pupil_y += points[i * 2 + 1];
        }
        const double shade = i < 6 ? 0 : i == 6 ? 128 : 255;
        cv::circle(gray, {static_cast<int>(points[i * 2]), static_cast<int>(points[i * 2 + 1])}, 1, cv::Scalar(shade), 2);
    }
    constexpr int kPupilLandmarks = kLandmarks - kFirstPupilLandmark;
    return {static_cast<int>(pupil_x / kPupilLandmarks), static_cast<int>(pupil_y / kPupilLandmarks)};
}

}  // namespace etvr
