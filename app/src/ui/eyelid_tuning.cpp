#include "ui/eyelid_tuning.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include <fmt/format.h>

#include "core/i18n.hpp"
#include "pipeline/next_processing.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

constexpr float kPad = 4, kBarTop = 4, kBarBottom = 24, kTickSize = 11, kHeight = kBarBottom + 20;
constexpr float kMinWidth = 150;

float x_of(double value, float width) {
    const double t = (std::clamp(value, kLidBarMin, kLidBarMax) - kLidBarMin) / (kLidBarMax - kLidBarMin);
    return kPad + static_cast<float>(t) * (width - 2 * kPad);
}
double value_at(float x, float width) {
    if (width <= 2 * kPad) return kLidBarMin;
    const double value = kLidBarMin + static_cast<double>((x - kPad) / (width - 2 * kPad)) * (kLidBarMax - kLidBarMin);
    return std::clamp(value, kLidBarMin, kLidBarMax);
}

struct Bar {
    LidPoints points;
    std::optional<double> raw;
};

void paint_bar(cui_ctx* ctx, cui_rect area, void* user) {
    const auto& bar = *static_cast<const Bar*>(user);
    const theme::Palette& colors = theme::colors(ctx);
    const float bottom = area.y + kBarBottom;
    const auto x = [&](double value) { return area.x + x_of(value, area.w); };
    const auto block = [&](float x0, float x1, float y0, float y1, cui_color color) {
        if (x1 > x0) cui_draw_rect(ctx, {x0, y0, x1 - x0, y1 - y0}, CUI_CORNERS(0), color);
    };
    const auto line = [&](float at, float y0, float y1, float width, cui_color color) {
        block(at - width / 2, at + width / 2, y0, y1, color);
    };
    const float first = area.x + kPad, last = area.x + area.w - kPad, top = area.y + kBarTop;
    const float close = x(bar.points.close), widen = x(bar.points.widen);

    cui_draw_rect(ctx, area, CUI_CORNERS(6), colors.surface);
    block(first, close, top, bottom, colors.blink_zone);
    block(std::min(close, widen), std::max(close, widen), top, bottom, colors.panel);
    block(widen, last, top, bottom, colors.wide_zone);
    // Outside 0..1, which the eyelid never reaches
    block(first, x(0), top, bottom, colors.off_scale);
    block(x(1), last, top, bottom, colors.off_scale);
    for (const auto& [value, label] : {std::pair{0.0, "0"}, std::pair{1.0, "1"}}) {
        line(x(value), top, bottom + 2, 1, colors.muted);
        const float width = cui_measure_text(ctx, CUI_FONT_BODY, kTickSize, label, -1).width;
        cui_draw_text(ctx, CUI_FONT_BODY, kTickSize, {x(value) - width / 2, bottom + 3}, colors.muted, label, -1);
    }
    for (const auto& [at, color] : {std::pair{close, colors.blink_point}, std::pair{widen, colors.wide_point}}) {
        line(at, area.y + 1, bottom, 3, color);
        line(at, area.y, top, 6, color);
    }
    if (bar.raw) {
        const float at = x(*bar.raw);
        const std::array<cui_vec2, 3> marker{{{at - 4, area.y}, {at + 4, area.y}, {at, area.y + 7}}};
        line(at, area.y + 6, bottom, 1, colors.live);
        cui_draw_polygon(ctx, marker.data(), static_cast<int>(marker.size()), colors.live);
    }
}

// Between frames, in CUI's storage: zeroed at first
struct Drag {
    bool held;
    LidPoint which;
};

std::string readout(const char* key, std::optional<double> value) {
    return tr(key, {{"value", value ? fmt::format("{:.2f}", *value) : "--"}});
}

}  // namespace

LidPoint nearest_lid_point(double x, double close_x, double widen_x) {
    const double to_close = std::abs(x - close_x), to_widen = std::abs(x - widen_x);
    return to_close < to_widen || (to_close == to_widen && x <= (close_x + widen_x) / 2) ? LidPoint::Close : LidPoint::Widen;
}

LidPoints drag_lid_point(LidPoints points, LidPoint which, double value) {
    const auto rounded = [](double v) { return std::round(v * 100) / 100; };
    if (which == LidPoint::Close)
        points.close = rounded(std::max(kLidBarMin, std::min(value, points.widen - kLidBarGap)));
    else
        points.widen = rounded(std::min(kLidBarMax, std::max(value, points.close + kLidBarGap)));
    return points;
}

bool eyelid_bar(cui_ctx* ctx, const char* id, LidPoints& points, std::optional<double> raw, bool next) {
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10});
    Bar& bar = *static_cast<Bar*>(cui_frame_alloc(ctx, sizeof(Bar)));  // painted at the end of the frame
    cui_canvas_result area;
    {
        const auto box = ui::column(ctx, {.width = CUI_FILL, .min_width = kMinWidth});
        area = cui_canvas(ctx, id, CUI_FILL, CUI_PX(kHeight), paint_bar, &bar, 0);
    }
    if (area.hovered || area.pressed) cui_set_cursor(ctx, CUI_CURSOR_HAND);
    Drag& drag = *static_cast<Drag*>(cui_state(ctx, cui_make_id(ctx, id), sizeof(Drag)));
    const LidPoints before = points;
    if (area.pressed && area.rect.w > 0) {
        const float width = area.rect.w;
        if (!drag.held)
            drag.which = nearest_lid_point(static_cast<double>(area.mouse.x), static_cast<double>(x_of(points.close, width)),
                                           static_cast<double>(x_of(points.widen, width)));
        points = drag_lid_point(points, drag.which, value_at(area.mouse.x, width));
    }
    drag.held = area.pressed;
    bar = {points, raw};

    std::optional<double> adjusted;
    if (raw) {
        const LidThresholds thresholds{points.close, points.widen};
        adjusted = !next || custom_lid_thresholds(thresholds) ? remap_lid_openness(*raw, thresholds) : *raw;
    }
    float widest = 0;  // of the numbers, so that the bar does not move with them
    for (const char* key : {"algo_blink.readout_raw", "algo_blink.readout_adj"})
        for (const std::optional<double> value : {std::optional(0.88), std::optional<double>()})
            widest = std::max(widest, cui_measure_text(ctx, CUI_FONT_BODY, 12, readout(key, value).c_str(), -1).width);
    const auto numbers = ui::column(ctx, {.width = CUI_PX(std::ceil(widest) + 4), .gap = 2});
    ui::muted(ctx, readout("algo_blink.readout_raw", raw), {.nowrap = true, .tabular = true});
    ui::text(ctx, readout("algo_blink.readout_adj", adjusted), {.size = 12, .color = CUI_COLOR_ACCENT, .nowrap = true, .tabular = true});
    return points != before;
}

}  // namespace etvr
