// numpy's percentile (linear interpolation), with the same rounding
#pragma once
#include <vector>

namespace etvr {

// q in 0..100. values must not be empty. NaN when any value is NaN
double percentile(std::vector<double> values, double q);

}  // namespace etvr
