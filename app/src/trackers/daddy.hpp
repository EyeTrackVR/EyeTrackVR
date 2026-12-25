// DADDY landmark tracker: Deep leArning lanDmark Detection for eYes (daddy.py)
#pragma once
#include <functional>
#include <memory>
#include <vector>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

inline constexpr int kDaddyInputSize = 192;
inline constexpr int kDaddyHeatmapSize = 48;

// How its model is loaded
OnnxOptions daddy_options();

struct HeatmapPeak {
    double x = 0;
    double y = 0;
    float score = 0;  // the heatmap's maximum
};

// heatmaps: one CV_32F image per landmark. The brightest pixel of each, in heatmap pixels; (0, 0) when nothing is above 0
std::vector<HeatmapPeak> get_max_preds(const std::vector<cv::Mat>& heatmaps);
// The peaks to sub-pixel precision, scaled from a kDaddyHeatmapSize heatmap to an image of this size
std::vector<HeatmapPeak> get_final_preds(const std::vector<cv::Mat>& heatmaps, cv::Size2d image_size);

// One per eye, used on its tracking thread
class DaddyTracker {
public:
    // Loads the model (blocks, throws std::runtime_error). clock: seconds, for the smoothing. use_gpu: on a Mac the Neural
    // Engine may run the model; elsewhere the CPU always does, as in Python
    explicit DaddyTracker(const OnnxSessionFactory& factory = create_inference_session, std::function<double()> clock = now_s,
                          bool use_gpu = false);
    ~DaddyTracker();
    DaddyTracker(const DaddyTracker&) = delete;
    DaddyTracker& operator=(const DaddyTracker&) = delete;

    // Loads the model anew when this changes, and throws like the constructor. The smoothing goes on
    void use_gpu(bool wanted);
    // The pupil centre in whole pixels of gray (8-bit). Blocks for the inference, then draws the landmarks on gray.
    // Throws std::runtime_error when the inference fails
    cv::Point run(cv::Mat& gray);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
