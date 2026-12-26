// LEAP's model, loaded as the app does but without a wait for Core ML in the background
#pragma once
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "core/paths.hpp"
#include "doctest.h"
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

}  // namespace etvr
