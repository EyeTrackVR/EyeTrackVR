// Small functions shared by the two source files of next_refinement.hpp
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

namespace etvr::refinement {

// numpy's clip: NaN stays, and hi wins over a larger lo
inline double clip(double v, double lo, double hi) {
    const double low = v < lo ? lo : v;
    return low > hi ? hi : low;
}

inline constexpr double kZClip = 0.999;
// Gaze to z
inline double pre_tanh(double y) { return std::atanh(clip(y, -kZClip, kZClip)); }

// Of at least one value
inline double median(std::vector<double> values) {
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    if (values.size() % 2) return *middle;
    return (*std::max_element(values.begin(), middle) + *middle) / 2;
}

}  // namespace etvr::refinement
