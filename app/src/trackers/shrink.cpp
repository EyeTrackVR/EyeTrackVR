#include "trackers/shrink.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/imgproc.hpp>

namespace etvr {
namespace {

// How much of a source pixel is in a target pixel
struct Share {
    int source = 0;
    float weight = 0.0f;
};
// The shares of every target pixel along one side, one after the other, and where each target pixel's end
struct Shares {
    std::vector<Share> items;
    std::vector<size_t> ends;
};

// OpenCV's weights for INTER_AREA
Shares area_shares(int source, int target) {
    const double scale = static_cast<double>(source) / target;
    Shares shares;
    shares.items.reserve(static_cast<size_t>(source + 2 * target));
    shares.ends.reserve(static_cast<size_t>(target));
    for (int i = 0; i < target; ++i) {
        const double begin = i * scale, end = begin + scale;
        const double width = std::min(scale, source - begin);
        const int last = std::min(static_cast<int>(std::floor(end)), source - 1);
        const int first = std::min(static_cast<int>(std::ceil(begin)), last);
        if (first - begin > 1e-3) shares.items.push_back({first - 1, static_cast<float>((first - begin) / width)});
        for (int at = first; at < last; ++at) shares.items.push_back({at, static_cast<float>(1.0 / width)});
        if (end - last > 1e-3) shares.items.push_back({last, static_cast<float>(std::min(std::min(end - last, 1.0), width) / width)});
        shares.ends.push_back(shares.items.size());
    }
    return shares;
}

constexpr int kLanes = 4;

// The same with as many shares for every target pixel, zeros where it has fewer
struct Taps {
    int count = 0;
    std::vector<int> firsts;     // source pixels; the others follow
    std::vector<float> weights;  // of the first share of every target pixel, then of the second and so on
};

Taps area_taps(int source, int target) {
    const Shares shares = area_shares(source, target);
    Taps taps;
    size_t begin = 0;
    for (const size_t end : shares.ends) {
        taps.count = std::max(taps.count, static_cast<int>(end - begin));
        begin = end;
    }
    taps.weights.resize(static_cast<size_t>(target * taps.count), 0.0f);
    size_t item = 0;
    for (int i = 0; i < target; ++i) {
        const int first = std::min(shares.items[item].source, source - taps.count);
        taps.firsts.push_back(first);
        for (; item < shares.ends[static_cast<size_t>(i)]; ++item) {
            taps.weights[static_cast<size_t>((shares.items[item].source - first) * target + i)] = shares.items[item].weight;
        }
    }
    return taps;
}

// The weighted sum of some rows
void mix_rows(const cv::Mat& source, const Share* shares, size_t rows, float* sum, int count) {
    constexpr int kStep = 4 * kLanes;
    int i = 0;
    for (; i <= count - kStep; i += kStep) {
        cv::v_float32x4 a = cv::v_setzero_f32(), b = a, c = a, d = a;
        for (size_t row = 0; row < rows; ++row) {
            const cv::v_float32x4 weight = cv::v_setall_f32(shares[row].weight);
            cv::v_uint16x8 low, high;
            cv::v_uint32x4 values[4];
            cv::v_expand(cv::v_load(source.ptr(shares[row].source) + i), low, high);
            cv::v_expand(low, values[0], values[1]);
            cv::v_expand(high, values[2], values[3]);
            a = cv::v_muladd(cv::v_cvt_f32(cv::v_reinterpret_as_s32(values[0])), weight, a);
            b = cv::v_muladd(cv::v_cvt_f32(cv::v_reinterpret_as_s32(values[1])), weight, b);
            c = cv::v_muladd(cv::v_cvt_f32(cv::v_reinterpret_as_s32(values[2])), weight, c);
            d = cv::v_muladd(cv::v_cvt_f32(cv::v_reinterpret_as_s32(values[3])), weight, d);
        }
        cv::v_store(sum + i, a);
        cv::v_store(sum + i + kLanes, b);
        cv::v_store(sum + i + 2 * kLanes, c);
        cv::v_store(sum + i + 3 * kLanes, d);
    }
    for (; i < count; ++i) {
        sum[i] = 0.0f;
        for (size_t row = 0; row < rows; ++row) sum[i] += static_cast<float>(source.ptr(shares[row].source)[i]) * shares[row].weight;
    }
}

// The pixels of one row of the target, from the sums of the source's rows. Count: that of taps, or 0 for any
template <int Count>
void put_colors(const float* sum, const Taps& taps, uchar* out) {
    const int count = Count ? Count : taps.count, width = static_cast<int>(taps.firsts.size());
    const int* firsts = taps.firsts.data();
    const auto pixel = [&](int x) {
        const float *from = sum + 3 * firsts[x], *weights = taps.weights.data() + x;
        cv::v_float32x4 mixed = cv::v_setzero_f32();
        for (int i = 0; i < count; ++i) mixed = cv::v_muladd(cv::v_load(from + 3 * i), cv::v_setall_f32(weights[i * width]), mixed);
        return cv::v_round(mixed);
    };
    int x = 0;
    for (; 3 * x <= 3 * width - 16; x += 4) {  // writes 16 bytes, of which 12 stay
        const cv::v_uint8x16 four = cv::v_pack_u(cv::v_pack(pixel(x), pixel(x + 1)), cv::v_pack(pixel(x + 2), pixel(x + 3)));
        cv::v_store(out + 3 * x, cv::v_pack_triplets(four));
    }
    for (; x < width; ++x) {
        int values[kLanes];
        cv::v_store(values, pixel(x));
        for (int channel = 0; channel < 3; ++channel) out[3 * x + channel] = cv::saturate_cast<uchar>(values[channel]);
    }
}

template <int Count>
void put_grays(const float* sum, const Taps& taps, uchar* out) {
    const int count = Count ? Count : taps.count, width = static_cast<int>(taps.firsts.size());
    const int* firsts = taps.firsts.data();
    for (int x = 0; x < width; x += kLanes) {
        const int at = std::min(x, width - kLanes);  // the last ones again when there are not four
        const float *from[kLanes] = {sum + firsts[at], sum + firsts[at + 1], sum + firsts[at + 2], sum + firsts[at + 3]};
        const float* weights = taps.weights.data() + at;
        cv::v_float32x4 mixed = cv::v_setzero_f32();
        for (int i = 0; i < count; ++i) {
            mixed = cv::v_muladd(cv::v_float32x4(from[0][i], from[1][i], from[2][i], from[3][i]), cv::v_load(weights + i * width), mixed);
        }
        const cv::v_int16x8 halves = cv::v_pack(cv::v_round(mixed), cv::v_setzero_s32());
        uchar bytes[2 * 8];
        cv::v_store(bytes, cv::v_pack_u(halves, halves));
        std::memcpy(out + at, bytes, kLanes);
    }
}

template <int Count>
void put_row(const float* sum, const Taps& taps, int channels, uchar* out) {
    channels == 3 ? put_colors<Count>(sum, taps, out) : put_grays<Count>(sum, taps, out);
}

}  // namespace

void resize_area(const cv::Mat& from, cv::Mat& to, cv::Size size) {
    const int channels = from.channels();
    const bool whole_factor = from.cols % size.width == 0 && from.rows % size.height == 0;
    if (from.depth() != CV_8U || (channels != 1 && channels != 3) || from.cols <= size.width || from.rows <= size.height || whole_factor ||
        size.width < kLanes) {
        cv::resize(from, to, size, 0, 0, cv::INTER_AREA);
        return;
    }
    const cv::Mat source = from;  // keeps its pixels: to may be the same picture
    to = cv::Mat(size, source.type());
    const Shares rows = area_shares(source.rows, size.height);
    const Taps columns = area_taps(source.cols, size.width);
    std::vector<float> sum(static_cast<size_t>(source.cols * channels) + 1);  // one more, as colors are read 4 values at a time
    const auto put = columns.count == 2 ? put_row<2> : columns.count == 3 ? put_row<3> : columns.count == 4 ? put_row<4> : put_row<0>;
    size_t row = 0;
    for (int y = 0; y < size.height; ++y) {
        const size_t end = rows.ends[static_cast<size_t>(y)];
        mix_rows(source, rows.items.data() + row, end - row, sum.data(), source.cols * channels);
        row = end;
        put(sum.data(), columns, channels, to.ptr(y));
    }
}

}  // namespace etvr
