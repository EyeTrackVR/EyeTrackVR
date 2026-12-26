#include "trackers/winograd.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

#include <opencv2/core.hpp>

#include "doctest.h"

using namespace etvr;

TEST_CASE("a 3 x 3 convolution with fewer multiplications gives what the plain formula gives") {
    cv::RNG random(3);
    const auto noise = [&](int count) {
        std::vector<float> values(static_cast<std::size_t>(count));
        for (float& value : values) value = random.uniform(-1.0f, 1.0f);
        return values;
    };
    for (const WinogradShape shape : {WinogradShape{4, 8, 1, 1}, {4, 8, 4, 8}, {8, 16, 7, 13}, {12, 8, 9, 30}, {4, 24, 14, 59}}) {
        const auto [inputs, outputs, height, width] = shape;
        CAPTURE(width);
        const auto input = noise(inputs * height * width), filters = noise(outputs * inputs * 9), bias = noise(outputs);
        // One more number, which must stay as it is
        std::vector<float> output(static_cast<std::size_t>(outputs * height * width + 1), 9.0f);
        winograd_conv(shape, input.data(), winograd_filters(inputs, outputs, filters.data()).data(), bias.data(), output.data());
        double worst = 0;
        for (int i = 0; i < outputs * height * width; ++i) {
            const int to = i / (height * width), y = i / width % height, x = i % width;
            double sum = bias[static_cast<std::size_t>(to)];
            for (int from = 0; from < inputs; ++from) {
                for (int tap = 0; tap < 9; ++tap) {
                    const int row = y + tap / 3 - 1, column = x + tap % 3 - 1;
                    if (row < 0 || row >= height || column < 0 || column >= width) continue;
                    sum += double{filters[static_cast<std::size_t>((to * inputs + from) * 9 + tap)]} *
                           input[static_cast<std::size_t>((from * height + row) * width + column)];
                }
            }
            worst = std::max(worst, std::abs(sum - output[static_cast<std::size_t>(i)]));
        }
        CHECK(worst < 5e-5);
        CHECK(output.back() == 9.0f);
    }
}
