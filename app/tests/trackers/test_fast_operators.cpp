// The operators of our own against the plain formulas of ONNX
#include "trackers/fast_operators.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include <opencv2/core.hpp>

#include "doctest.h"

using namespace etvr;

namespace {

std::vector<float> noise(int count, double from = -1.0, double to = 1.0) {
    static cv::RNG random(7);
    cv::Mat values(1, count, CV_32F);
    random.fill(values, cv::RNG::UNIFORM, from, to);
    return {values.begin<float>(), values.end<float>()};
}

double worst(const std::vector<float>& a, const std::vector<float>& b) { return cv::norm(cv::Mat(a), cv::Mat(b), cv::NORM_INF); }

std::vector<float> plain_conv(const DepthwiseShape& shape, int channels, const std::vector<float>& input, const std::vector<float>& filters,
                              const std::vector<float>& bias) {
    std::vector<float> output;
    for (int channel = 0; channel < channels; ++channel) {
        for (int y = 0; y < shape.out_height(); ++y) {
            for (int x = 0; x < shape.out_width(); ++x) {
                double sum = bias.empty() ? 0.0 : bias[channel];
                for (int i = 0; i < shape.kernel * shape.kernel; ++i) {
                    const int row = y * shape.stride + i / shape.kernel - shape.pad, column = x * shape.stride + i % shape.kernel - shape.pad;
                    if (row < 0 || row >= shape.height || column < 0 || column >= shape.width) continue;
                    sum += filters[channel * shape.kernel * shape.kernel + i] * input[(channel * shape.height + row) * shape.width + column];
                }
                output.push_back(static_cast<float>(sum));
            }
        }
    }
    return output;
}

}  // namespace

TEST_CASE("a depthwise convolution of any size") {
    constexpr int kChannels = 2;
    for (const int kernel : {2, 3, 5, 7}) {
        for (const int stride : {1, 2, 3}) {
            for (const int pad : {0, kernel / 2}) {
                for (int width = kernel; width < 40; width += 3) {
                    const DepthwiseShape shape{kernel + width % 6, width, kernel, stride, pad};
                    CAPTURE(kernel);
                    CAPTURE(stride);
                    CAPTURE(pad);
                    CAPTURE(width);
                    const auto input = noise(kChannels * shape.height * width), filters = noise(kChannels * kernel * kernel);
                    const auto bias = width % 2 ? noise(kChannels) : std::vector<float>{};
                    // One more number, which must stay as it is
                    std::vector<float> output(kChannels * shape.out_height() * shape.out_width() + 1, 9.0f);
                    depthwise_conv(shape, kChannels, input.data(), filters.data(), bias.empty() ? nullptr : bias.data(), output.data());
                    CHECK(output.back() == 9.0f);
                    output.pop_back();
                    CHECK(worst(output, plain_conv(shape, kChannels, input, filters, bias)) < 1e-5);
                }
            }
        }
    }
}

TEST_CASE("filters that all look at one channel") {
    DepthwiseShape shape{9, 14, 5, 2, 2};
    const auto input = noise(9 * 14), filters = noise(3 * 25), bias = noise(3);
    std::vector<float> three, output(static_cast<size_t>(3 * shape.out_height() * shape.out_width()));
    for (int i = 0; i < 3; ++i) three.insert(three.end(), input.begin(), input.end());
    shape.same_input = true;
    depthwise_conv(shape, 3, input.data(), filters.data(), bias.data(), output.data());
    CHECK(worst(output, plain_conv(shape, 3, three, filters, bias)) < 1e-5);
}

TEST_CASE("the mean of channels") {
    for (const int channels : {1, 3, 4}) {
        for (const int pixels : {3, 16, 37}) {
            const std::vector<float> input = noise(channels * pixels, 0.0, 255.0);
            std::vector<float> output(static_cast<size_t>(pixels)), expected;
            for (int i = 0; i < pixels; ++i) {
                double sum = 0.0;
                for (int channel = 0; channel < channels; ++channel) sum += input[static_cast<size_t>(channel * pixels + i)];
                expected.push_back(static_cast<float>(sum / channels));
            }
            channel_mean(input.data(), static_cast<size_t>(channels), static_cast<size_t>(pixels), output.data());
            CHECK(worst(output, expected) < 1e-4);
        }
    }
}

TEST_CASE("hard swish") {
    std::vector<float> input = noise(37, -5.0, 5.0), output(input.size()), expected;
    input[0] = -3.0f;
    input[1] = 3.0f;
    for (const float x : input) expected.push_back(x * std::clamp(x + 3.0f, 0.0f, 6.0f) / 6.0f);
    hard_swish(input.data(), output.data(), input.size());
    CHECK(worst(output, expected) < 1e-6);
}

TEST_CASE("a linear resize keeps the corners") {
    const std::vector<float> input = {0, 1, 2, 10, 11, 12};  // 2 x 3
    std::vector<float> output(3 * 5);
    resize_linear(input.data(), 2, 3, output.data(), 3, 5);
    const std::vector<float> expected = {0, 0.5, 1, 1.5, 2, 5, 5.5, 6, 6.5, 7, 10, 10.5, 11, 11.5, 12};
    CHECK(worst(output, expected) < 1e-6);
    resize_linear(input.data(), 2, 3, output.data(), 1, 1);
    CHECK(output[0] == 0.0f);
}
