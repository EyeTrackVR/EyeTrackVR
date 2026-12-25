// What a gaze range check found, in words (gaze_range_report.py)
#include <fmt/ranges.h>

#include <algorithm>
#include <string_view>

#include "calibration/gaze_range_check.hpp"
#include "calibration/overlay_launch.hpp"
#include "core/i18n.hpp"

namespace etvr::range_check {
namespace {

std::string sides(const Result& result, bool cardinal) {
    constexpr std::string_view kCardinal[] = {"up", "down", "left", "right"};
    std::vector<std::string> sides;
    for (const RayResult& ray : result.rays) {
        const bool is_cardinal = std::find(std::begin(kCardinal), std::end(kCardinal), ray.name) != std::end(kCardinal);
        if (is_cardinal != cardinal) continue;
        sides.push_back(tr("range_check.side", {{"direction", tr("range_check." + ray.name)},
                                                {"verified", fmt::format("{:.0f}", ray.verified_deg)},
                                                {"shown", fmt::format("{:.0f}", ray.shown_deg)}}));
    }
    return fmt::format("{}", fmt::join(sides, ", "));
}

}  // namespace

std::string headset_report(const std::optional<Result>& result, bool no_range) {
    if (!result) return tr(no_range ? "range_check.no_range" : "range_check.stopped");
    if (!result->tracked) return tr("range_check.not_tracked");
    return headset_text({tr("range_check.title"), tr("range_check.verified", {{"error", fmt::format("{:.1f}", result->max.error)}}),
                         sides(*result, true), sides(*result, false)});
}

std::string log_report(const std::optional<Result>& result, bool no_range) {
    if (!result || !result->tracked) return headset_report(result, no_range);
    const auto [yaw, up, down] = result->limits;
    return headset_report(result) + "\n" +
           tr("range_check.limits",
              {{"yaw", fmt::format("{:.0f}", yaw)}, {"up", fmt::format("{:.0f}", up)}, {"down", fmt::format("{:.0f}", down)}});
}

}  // namespace etvr::range_check
