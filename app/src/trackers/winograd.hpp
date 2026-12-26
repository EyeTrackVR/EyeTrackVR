// 3 x 3 convolutions with a quarter of the multiplications (Winograd's F(4x4, 3x3)). The results are the same but for the last
// digits
#pragma once
#include <vector>

namespace etvr {

struct WinogradShape {
    int inputs = 0, outputs = 0;  // channels, multiples of 4 and 8
    int height = 0, width = 0;    // of the picture. One row of zeros around it keeps the size
};

// The filters (outputs x inputs x 3 x 3) as winograd_conv() takes them: 36 x outputs x inputs numbers
std::vector<float> winograd_filters(int inputs, int outputs, const float* filters);
// bias: one per output
void winograd_conv(const WinogradShape& shape, const float* input, const float* filters, const float* bias, float* output);

}  // namespace etvr
