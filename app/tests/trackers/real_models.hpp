// The models of LEAP and DADDY, loaded as the app does but without a wait for Core ML in the background
#pragma once
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "core/paths.hpp"
#include "doctest.h"
#include "golden_images.hpp"
#include "trackers/daddy.hpp"
#include "trackers/onnx_runtime.hpp"

namespace etvr {

// The eye tracking model of LEAP
inline std::unique_ptr<OnnxSession> pfld(bool use_gpu) {
    OnnxOptions options;
    options.mem_pattern = false;
    options.background = false;
    return create_inference_session(paths::resource("assets/models/pfld-sim.onnx"), options, use_gpu, "test", log::Logger("test"));
}

inline std::vector<float> landmarks(OnnxSession& session) {
    std::vector<float> pixels(112 * 112);
    for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<float>(i % 112) / 111.0f;
    std::vector<Tensor> outputs;
    session.run({TensorType::Float32, pixels.data(), {1, 1, 112, 112}}, outputs);
    CHECK(outputs.at(0).shape == std::vector<int64_t>{1, 14});
    return outputs[0].data;
}

inline void check_near(const std::vector<float>& actual, const std::vector<float>& expected, double tolerance) {
    REQUIRE(actual.size() == expected.size());
    for (size_t i = 0; i < actual.size(); ++i) CHECK(std::abs(actual[i] - expected[i]) < tolerance);
}

// What DADDY's model sees in a picture: 11 heatmaps
inline std::vector<float> heatmaps(OnnxSession& session, const std::string& picture) {
    cv::Mat pixels;
    cv::resize(golden_image(picture), pixels, {kDaddyInputSize, kDaddyInputSize});
    pixels.convertTo(pixels, CV_32F, 1 / 255.0);
    std::vector<Tensor> outputs;
    session.run({TensorType::Float32, pixels.data, {1, 1, kDaddyInputSize, kDaddyInputSize}}, outputs);
    CHECK(outputs.at(0).shape == std::vector<int64_t>{1, 11, kDaddyHeatmapSize, kDaddyHeatmapSize});
    return outputs[0].data;
}

inline std::unique_ptr<OnnxSession> daddy(bool use_gpu) {
    OnnxOptions options = daddy_options();
    options.background = false;
    return create_inference_session(paths::resource("assets/models/daddy230210.onnx"), options, use_gpu, "test", log::Logger("test"));
}

// In shares of the picture
inline std::vector<float> daddy_landmarks(OnnxSession& session, const std::string& picture) {
    std::vector<float> values = heatmaps(session, picture), points;
    std::vector<cv::Mat> maps;
    for (int i = 0; i < 11; ++i) {
        maps.emplace_back(kDaddyHeatmapSize, kDaddyHeatmapSize, CV_32F, &values[i * kDaddyHeatmapSize * kDaddyHeatmapSize]);
    }
    for (const HeatmapPeak& peak : get_final_preds(maps, {1, 1})) {
        points.push_back(static_cast<float>(peak.x));
        points.push_back(static_cast<float>(peak.y));
    }
    return points;
}

inline void check_like_the_cpu(OnnxSession& leap, OnnxSession& accelerated) {
    check_near(landmarks(leap), landmarks(*pfld(false)), 0.01);
    const auto cpu = daddy(false);
    for (const char* picture : {"eye_open.png", "eye_side.png", "eye_squint.png"}) {
        CAPTURE(picture);
        check_near(daddy_landmarks(accelerated, picture), daddy_landmarks(*cpu, picture), 0.01);
    }
}

}  // namespace etvr
