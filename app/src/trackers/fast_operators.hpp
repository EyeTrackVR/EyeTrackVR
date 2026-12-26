// Operators of the eye models that ONNX Runtime is slow at on this CPU, and the rewriting of a model to use them. The results
// are the same but for the last digits
#pragma once
#include <cstddef>
#include <cstdint>

#include "trackers/onnx_model.hpp"

namespace Ort {
struct SessionOptions;
}

namespace etvr {

// Prepares a model for the CPU; one of halves stays as it is. A session made of it needs add_fast_operators(). Throws
// std::runtime_error for a model it cannot read
void prepare_for_cpu(onnx::Model& model);
void add_fast_operators(Ort::SessionOptions& options);

// A convolution with square filters that each look at one channel
struct DepthwiseShape {
    int height = 0, width = 0;  // of the input
    int kernel = 3;
    int stride = 1;
    int pad = 1;              // zeros on every side
    bool same_input = false;  // one channel, which all filters look at

    int out_height() const { return (height + 2 * pad - kernel) / stride + 1; }
    int out_width() const { return (width + 2 * pad - kernel) / stride + 1; }
};
// channels: of the output, one after the other. bias: one per channel, or nullptr
void depthwise_conv(const DepthwiseShape& shape, int channels, const float* input, const float* filters, const float* bias, float* output);

// The mean of all channels for every pixel; the channels lie one after the other
void channel_mean(const float* input, size_t channels, size_t pixels, float* output);

// x * clip(x + 3, 0, 6) / 6
void hard_swish(const float* input, float* output, size_t count);

}  // namespace etvr
