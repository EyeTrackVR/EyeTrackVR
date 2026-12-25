// The bar that shows an eye's blink point and wide-eye point next to its live eyelid, on the Algorithm page's advanced
// settings (the threshold visualizer of settings/modules/blink_algo_module.py)
#pragma once
#include <cui/cui.h>

#include <optional>

#include "core/eye.hpp"

namespace etvr {

inline constexpr double kLidBarMin = -0.3, kLidBarMax = 1.3;  // its range, past the 0..1 of the eyelid
inline constexpr double kLidBarGap = 0.02;                    // the points stay this far apart when dragged

struct LidPoints {
    double close = 0;
    double widen = 0;
    bool operator==(const LidPoints&) const = default;
};
enum class LidPoint { Close, Widen };

// The point a press at x takes, all in the same unit
LidPoint nearest_lid_point(double x, double close_x, double widen_x);
// points with one of them dragged to value: 2 decimals, inside the bar, not past the other
LidPoints drag_lid_point(LidPoints points, LidPoint which, double value);

// Fills the width. raw: the live openness, nullopt without one. True when a point was dragged
bool eyelid_bar(cui_ctx* ctx, const char* id, LidPoints& points, std::optional<double> raw);

}  // namespace etvr
