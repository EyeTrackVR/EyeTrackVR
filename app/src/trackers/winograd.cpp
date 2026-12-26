#include "trackers/winograd.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

#include <opencv2/core/hal/intrin.hpp>

namespace etvr {
namespace {

using cv::v_float32x4;
constexpr int kLanes = 4;
constexpr int kTile = 4;    // pixels of the output at once, in both directions
constexpr int kPoints = 6;  // what they need of the input, and the size of the transformed tiles
constexpr int kBands = kPoints * kPoints;
constexpr int kPacked = 8;  // outputs side by side in the prepared filters

template <int Rows, int Columns>
using Matrix = float[Rows][Columns];

constexpr Matrix<6, 3> kFilterTransform = {{1.0f / 4, 0, 0},
                                           {-1.0f / 6, -1.0f / 6, -1.0f / 6},
                                           {-1.0f / 6, 1.0f / 6, -1.0f / 6},
                                           {1.0f / 24, 1.0f / 12, 1.0f / 6},
                                           {1.0f / 24, -1.0f / 12, 1.0f / 6},
                                           {0, 0, 1}};
constexpr Matrix<6, 6> kInputTransform = {{4, 0, -5, 0, 1, 0},  {0, -4, -4, 1, 1, 0}, {0, 4, -4, -1, 1, 0},
                                          {0, -2, -1, 2, 1, 0}, {0, 2, -1, -2, 1, 0}, {0, 4, 0, -5, 0, 1}};
constexpr Matrix<4, 6> kOutputTransform = {{1, 1, 1, 1, 1, 0}, {0, 1, -1, 2, -2, 0}, {0, 1, 1, 4, 4, 0}, {0, 1, -1, 8, -8, 1}};

// Row Row of the matrix times the vectors from[0], from[Step], ..
template <const auto& M, int Row, int Step, std::size_t... Column>
v_float32x4 combine(const v_float32x4* from, std::index_sequence<Column...>) {
    v_float32x4 sum = cv::v_setzero_f32();
    const auto add = [&]<std::size_t C>() {
        if constexpr (M[Row][C] != 0) sum = cv::v_muladd(from[C * Step], cv::v_setall_f32(M[Row][C]), sum);
    };
    (add.template operator()<Column>(), ...);
    return sum;
}

// M * from * M^T, for four channels at once
template <const auto& M, int Rows, std::size_t... Row>
void transform(const v_float32x4* from, v_float32x4* to, std::index_sequence<Row...>) {
    constexpr auto kColumns = std::make_index_sequence<kPoints>();
    v_float32x4 half[Rows * kPoints];
    for (int x = 0; x < kPoints; ++x) ((half[Row * kPoints + x] = combine<M, Row, kPoints>(from + x, kColumns)), ...);
    for (int y = 0; y < Rows; ++y) ((to[y * Rows + static_cast<int>(Row)] = combine<M, Row, 1>(half + y * kPoints, kColumns)), ...);
}

// One band of Tiles tiles: for eight outputs, the sum over all inputs
template <int Tiles>
void multiply(const float* tiles, int inputs, const float* filters, float* to, int outputs) {
    v_float32x4 sums[Tiles][2];
    for (auto& sum : sums) sum[0] = sum[1] = cv::v_setzero_f32();
    for (int input = 0; input < inputs; ++input, filters += kPacked) {
        const v_float32x4 low = cv::v_load(filters), high = cv::v_load(filters + kLanes);
        for (int tile = 0; tile < Tiles; ++tile) {
            const v_float32x4 value = cv::v_setall_f32(tiles[tile * inputs + input]);
            sums[tile][0] = cv::v_muladd(low, value, sums[tile][0]);
            sums[tile][1] = cv::v_muladd(high, value, sums[tile][1]);
        }
    }
    for (int tile = 0; tile < Tiles; ++tile) {
        cv::v_store(to + tile * outputs, sums[tile][0]);
        cv::v_store(to + tile * outputs + kLanes, sums[tile][1]);
    }
}

}  // namespace

std::vector<float> winograd_filters(int inputs, int outputs, const float* filters) {
    std::vector<float> prepared(static_cast<std::size_t>(kBands) * inputs * outputs);
    for (int output = 0; output < outputs; ++output) {
        for (int input = 0; input < inputs; ++input, filters += 9) {
            for (int band = 0; band < kBands; ++band) {
                double sum = 0;
                for (int i = 0; i < 9; ++i) {
                    sum += double{kFilterTransform[band / kPoints][i / 3]} * kFilterTransform[band % kPoints][i % 3] * filters[i];
                }
                const std::ptrdiff_t block = band * outputs + output / kPacked * kPacked;
                prepared[static_cast<std::size_t>(block * inputs + input * kPacked + output % kPacked)] = static_cast<float>(sum);
            }
        }
    }
    return prepared;
}

void winograd_conv(const WinogradShape& shape, const float* input, const float* filters, const float* bias, float* output) {
    const int inputs = shape.inputs, outputs = shape.outputs, height = shape.height, width = shape.width;
    const int across = (width + kTile - 1) / kTile;
    // The rows of one line of tiles, with zeros around the picture
    const int line = across * kTile + 2;
    std::vector<float> rows(static_cast<std::size_t>(kLanes * kPoints * line));
    // Band, tile, channel
    std::vector<float> bands(static_cast<std::size_t>(kBands * across * inputs)), sums(static_cast<std::size_t>(kBands * across * outputs));
    v_float32x4 tile[kBands], transformed[kBands];
    for (int top = 0; top < height; top += kTile) {
        for (int channel = 0; channel < inputs; channel += kLanes) {
            std::fill(rows.begin(), rows.end(), 0.0f);
            for (int i = 0; i < kLanes * kPoints; ++i) {
                const int y = top - 1 + i % kPoints;
                if (y < 0 || y >= height) continue;
                const float* from = input + (static_cast<std::ptrdiff_t>(channel + i / kPoints) * height + y) * width;
                std::copy(from, from + width, rows.data() + i * line + 1);
            }
            for (int at = 0; at < across; ++at) {
                for (int y = 0; y < kPoints; ++y) {
                    const float* from = rows.data() + y * line + at * kTile;
                    const auto pixels = [&](int x, v_float32x4* to) {
                        v_float32x4 of[kLanes];
                        for (int i = 0; i < kLanes; ++i) of[i] = cv::v_load(from + i * kPoints * line + x);
                        cv::v_transpose4x4(of[0], of[1], of[2], of[3], to[0], to[1], to[2], to[3]);
                    };
                    v_float32x4 last[kLanes];
                    pixels(0, tile + y * kPoints);
                    pixels(kPoints - kLanes, last);
                    tile[y * kPoints + 4] = last[2];
                    tile[y * kPoints + 5] = last[3];
                }
                transform<kInputTransform, kPoints>(tile, transformed, std::make_index_sequence<kPoints>());
                for (int band = 0; band < kBands; ++band) {
                    cv::v_store(bands.data() + (band * across + at) * inputs + channel, transformed[band]);
                }
            }
        }
        for (int band = 0; band < kBands; ++band) {
            for (int first = 0; first < outputs; first += kPacked) {
                const float* prepared = filters + (static_cast<std::ptrdiff_t>(band) * outputs + first) * inputs;
                const float* from = bands.data() + band * across * inputs;
                float* to = sums.data() + band * across * outputs + first;
                const auto run = [&]<int Tiles>(int& at) {
                    for (; at <= across - Tiles; at += Tiles) multiply<Tiles>(from + at * inputs, inputs, prepared, to + at * outputs, outputs);
                };
                int at = 0;
                run.template operator()<8>(at);
                run.template operator()<4>(at);
                run.template operator()<2>(at);
                run.template operator()<1>(at);
            }
        }
        for (int channel = 0; channel < outputs; channel += kLanes) {
            const v_float32x4 start = cv::v_load(bias + channel), one = cv::v_setall_f32(1.0f);
            for (int at = 0; at < across; ++at) {
                for (int band = 0; band < kBands; ++band) tile[band] = cv::v_load(sums.data() + (band * across + at) * outputs + channel);
                transform<kOutputTransform, kTile>(tile, transformed, std::make_index_sequence<kTile>());
                const int left = at * kTile, wide = std::min(kTile, width - left);
                for (int y = 0; y < std::min(kTile, height - top); ++y) {
                    v_float32x4* pixels = transformed + y * kTile;
                    for (int x = 0; x < kTile; ++x) pixels[x] = cv::v_muladd(pixels[x], one, start);
                    v_float32x4 of[kLanes];
                    cv::v_transpose4x4(pixels[0], pixels[1], pixels[2], pixels[3], of[0], of[1], of[2], of[3]);
                    for (int i = 0; i < kLanes; ++i) {
                        float* to = output + (static_cast<std::ptrdiff_t>(channel + i) * height + top + y) * width + left;
                        float row[kLanes];
                        cv::v_store(row, of[i]);
                        std::copy(row, row + wide, to);
                    }
                }
            }
        }
    }
}

}  // namespace etvr
