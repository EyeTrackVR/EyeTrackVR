// Python's round(value, 3)
#pragma once
#include <fmt/format.h>

#include <cmath>

namespace etvr::contrib {

// By the exact decimal digits, which value * 1000 would lose
inline double round3(double value) {
    double digits = 0;
    for (const char c : fmt::format("{:.3f}", std::fabs(value)))
        if (c != '.') digits = digits * 10 + (c - '0');
    return std::copysign(digits / 1000.0, value);
}

}  // namespace etvr::contrib
