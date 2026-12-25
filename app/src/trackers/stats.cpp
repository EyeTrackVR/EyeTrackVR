#include "trackers/stats.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace etvr {

double percentile(std::vector<double> values, double q) {
    if (std::any_of(values.begin(), values.end(), [](double v) { return std::isnan(v); })) return std::numeric_limits<double>::quiet_NaN();
    const double position = static_cast<double>(values.size() - 1) * (q / 100.0);
    const auto index = static_cast<size_t>(position);
    const auto at = values.begin() + static_cast<std::ptrdiff_t>(index);
    std::nth_element(values.begin(), at, values.end());
    const double low = *at;
    if (index + 1 >= values.size()) return low;
    const double high = *std::min_element(at + 1, values.end());
    const double t = position - static_cast<double>(index);
    const double difference = high - low;
    return t < 0.5 ? low + difference * t : high - difference * (1 - t);
}

}  // namespace etvr
