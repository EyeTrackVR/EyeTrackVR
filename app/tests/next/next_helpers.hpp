// Shared by the tests of the NEXT models: golden data, the pictures it was made on, and a stand-in for ONNX Runtime
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "doctest.h"
#include "trackers/onnx_runtime.hpp"

namespace etvr::next_test {

inline Json load_golden(const std::string& name) {
    std::ifstream file(ETVR_FIXTURES "/next/" + name);
    REQUIRE(file);
    return Json::parse(file);
}

template <class Values>
void check_near(const Values& got, const Json& want, double tolerance, const char* what) {
    REQUIRE(static_cast<size_t>(std::size(got)) == want.size());
    size_t i = 0;
    for (const double value : got) {
        const double expected = want[i];
        INFO(what << "[" << i << "]: got " << value << ", want " << expected);
        CHECK(std::abs(value - expected) <= tolerance);
        ++i;
    }
}

// The picture of next_models.py
inline cv::Mat picture(int size, int cx, int cy, int opening) {
    cv::Mat image(size, size, CV_8UC3);
    const int iris = (size / 5) * (size / 5), pupil = (size / 11) * (size / 11);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const int d = (x - cx) * (x - cx) + (y - cy) * (y - cy);
            int v = 150 + (x * 3 + y * 5) % 23;
            if (d < iris) v = 95 + (x + y) % 7;
            if (d < pupil) v = 18;
            if (std::abs(y - size / 2) > opening) v = 120 + (x + 2 * y) % 31;
            image.at<cv::Vec3b>(y, x) = cv::Vec3b(static_cast<uchar>(v), static_cast<uchar>(v + 8), static_cast<uchar>(v + 16));
        }
    }
    return image;
}
inline cv::Mat picture(int size, const Json& pose) { return picture(size, pose[0], pose[1], pose[2]); }

// What a fake session was asked and what it answers. Shared with the test
struct FakeModel {
    std::vector<TensorInfo> inputs;
    std::vector<TensorInfo> outputs;
    std::map<std::string, std::string> metadata;
    std::function<std::vector<float>()> answer;  // the first output; may throw

    std::vector<float> input;  // of the last run
    int runs = 0;
};

class FakeSession : public OnnxSession {
public:
    explicit FakeSession(std::shared_ptr<FakeModel> model) : model_(std::move(model)) {}
    const std::vector<TensorInfo>& inputs() const override { return model_->inputs; }
    const std::vector<TensorInfo>& outputs() const override { return model_->outputs; }
    const std::map<std::string, std::string>& metadata() const override { return model_->metadata; }
    const std::vector<std::string>& providers() const override { return providers_; }
    void run(const TensorView& input, std::vector<Tensor>& outputs) override {
        ++model_->runs;
        size_t count = 1;
        for (const int64_t size : input.shape) count *= static_cast<size_t>(size);
        const auto* data = static_cast<const float*>(input.data);
        model_->input.assign(data, data + count);
        outputs.resize(1);
        outputs[0].data = model_->answer();
        outputs[0].shape = {1, static_cast<int64_t>(outputs[0].data.size())};
    }

private:
    std::shared_ptr<FakeModel> model_;
    std::vector<std::string> providers_{"CPUExecutionProvider"};
};

// A model without pupil, feat or tap that answers with its own numbers
inline std::shared_ptr<FakeModel> fake_model(int channels, int size, std::vector<float> values) {
    auto model = std::make_shared<FakeModel>();
    model->inputs = {{"input", TensorType::Float32, {-1, channels, size, size}}};
    model->outputs = {{"output", TensorType::Float32, {-1, static_cast<int64_t>(values.size())}}};
    model->metadata = {{"preprocess", "rgb-raw-0-255"}};
    model->answer = [values] { return values; };
    return model;
}

}  // namespace etvr::next_test
