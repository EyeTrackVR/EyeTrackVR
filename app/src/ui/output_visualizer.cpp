#include "ui/output_visualizer.hpp"
#include "ui/widgets.hpp"

#include <algorithm>
#include <cmath>

#include "core/i18n.hpp"
#include "ui/theme.hpp"

namespace etvr::ui {

namespace {

constexpr float kBaseWidth = 200;

struct Layout {
    float unit, pad, gap, bar, gaze;  // pad: above and below. bar: a bar's width. gaze: the panel's side
    explicit Layout(float width)
        : unit(width / kBaseWidth), pad(std::max(3.0f, 8 * unit)), gap(std::max(2.0f, 6 * unit)), bar(std::max(8.0f, 28 * unit)),
          gaze(width - 2 * (bar + gap)) {}
};

struct Output {
    enum class State { Idle, Failed, Tracked } state = State::Idle;
    float x = 0, y = 0;  // of the dot from the panel's centre, 1: at the edge
    float pupil = 0.5f;  // 0 to 1
    float lid = -1;      // 0 to 1, negative: unknown
    float brow = 0.5f;
    const char* no_track = "";
};

Output output_of(const EyeInfo& info) {
    Output out;
    if (info.info_type == EyeInfoOrigin::Failure) {
        out.state = Output::State::Failed;
        return out;
    }
    out.state = Output::State::Tracked;
    // NEXT gaze is a fraction of the configured gaze limits, so the panel edge is that limit
    const double gain = info.info_type == EyeInfoOrigin::Next ? 1.0 : 2.75;
    if (!std::isnan(info.x) && !std::isnan(info.y)) {
        out.x = static_cast<float>(std::clamp(-info.x * gain, -2.0, 2.0));
        out.y = static_cast<float>(std::clamp(-info.y * gain, -2.0, 2.0));
    }
    const auto share = [](double value) { return static_cast<float>(std::clamp(value, 0.0, 1.0)); };
    if (std::isfinite(info.pupil_dilation)) out.pupil = share(info.pupil_dilation);
    if (!std::isnan(info.blink)) out.lid = share(info.blink);
    if (!std::isnan(info.eyebrow)) out.brow = share(info.eyebrow);
    return out;
}

void paint_bar(cui_ctx* ctx, const theme::Palette& p, cui_rect track, float value, cui_color color, float unit) {
    cui_draw_rect_border(ctx, track, CUI_CORNERS(4 * unit), p.surface, p.border, 1);
    const float inset = std::max(2.0f, 3 * unit);
    const float middle = track.x + track.w / 2, tick = std::max(2.0f, 4 * unit);
    for (const float y : {track.y + inset, track.y + track.h - inset - 1})  // where the bar ends, under it
        cui_draw_rect(ctx, {middle - tick, y, 2 * tick, 1}, CUI_CORNERS(0), p.muted);
    if (value >= 0) {
        const float height = std::max(2.0f, value * (track.h - 2 * inset));
        cui_draw_rect(ctx, {track.x + inset, track.y + track.h - inset - height, track.w - 2 * inset, height},
                      CUI_CORNERS(std::min(2 * unit, height / 2)), color);
    }
}

void paint(cui_ctx* ctx, cui_rect area, void* user) {
    const auto& out = *static_cast<const Output*>(user);
    const theme::Palette& p = theme::colors(ctx);
    const Layout l(area.w);
    const float u = l.unit;
    if (out.state == Output::State::Failed) {
        cui_draw_rect(ctx, {area.x, area.y + l.pad, area.w, l.gaze}, CUI_CORNERS(6 * u), p.fail_bg);
        const float size = u >= 0.8f ? 13.0f : 10.0f;
        const cui_text_metrics text = cui_measure_text(ctx, CUI_FONT_BODY, size, out.no_track, -1);
        cui_draw_text(ctx, CUI_FONT_BODY, size, {area.x + (area.w - text.width) / 2, area.y + (area.h - text.height) / 2}, p.fail_fg,
                      out.no_track, -1);
        return;
    }
    const cui_rect panel{area.x, area.y + l.pad, l.gaze, l.gaze};
    const cui_vec2 centre{panel.x + panel.w / 2, panel.y + panel.h / 2};
    const float edge = 5 * u;
    cui_draw_rect_border(ctx, panel, CUI_CORNERS(6 * u), p.surface, p.border, 1);
    cui_draw_line(ctx, {centre.x, panel.y + edge}, {centre.x, panel.y + panel.h - edge}, 1, p.grid);
    cui_draw_line(ctx, {panel.x + edge, centre.y}, {panel.x + panel.w - edge, centre.y}, 1, p.grid);

    const bool tracked = out.state == Output::State::Tracked;
    if (tracked) {
        const float half = std::max(12 * u, l.gaze / 2 - 10 * u), margin = std::max(3.0f, 7 * u);
        const float x = std::clamp(centre.x + out.x * half, panel.x + margin, panel.x + panel.w - margin);
        const float y = std::clamp(centre.y + out.y * half, panel.y + margin, panel.y + panel.h - margin);
        const float room = std::min({x - panel.x, panel.x + panel.w - x, y - panel.y, panel.y + panel.h - y}) - 2;
        const float ring = std::min((7 + out.pupil * 34) * u, std::max(8 * u, room));
        cui_draw_rect_border(ctx, {x - ring, y - ring, 2 * ring, 2 * ring}, CUI_CORNERS(ring), CUI_TRANSPARENT, p.accent,
                             std::max(1.0f, 2 * u));
        cui_draw_circle(ctx, {x, y}, std::max(2.0f, 5 * u), p.gaze_dot);
    }
    cui_rect bar{panel.x + panel.w + l.gap, panel.y, l.bar, panel.h};
    paint_bar(ctx, p, bar, tracked ? out.lid : -1, p.accent, u);
    bar.x += l.bar + l.gap;
    paint_bar(ctx, p, bar, tracked ? out.brow : -1, p.brow, u);
}

}  // namespace

float output_visualizer_height(float width) {
    const Layout l(width);
    return l.gaze + 2 * l.pad;
}

void output_visualizer(cui_ctx* ctx, const char* id, const EyeInfo* info, float width) {
    Output out = info ? output_of(*info) : Output{};
    out.no_track = tr("camera.no_track").c_str();
    cui_canvas(ctx, id, CUI_PX(width), CUI_PX(output_visualizer_height(width)), paint, &out, sizeof out);
}

void output_legend(cui_ctx* ctx, bool brows) {
    const auto row = ui::row(ctx, {.gap = 18});
    const auto key = [&](const char* label, cui_color color) {
        const auto item = ui::row(ctx, {.gap = 5});
        { const auto dot = ui::column(ctx, {.width = CUI_PX(8), .height = CUI_PX(8), .bg = color, .radius = 4}); }
        ui::muted(ctx, tr(label));
    };
    const auto& colors = theme::colors(ctx);
    key("preferences.gaze", colors.gaze_dot);
    key("preferences.lid", colors.accent);
    if (brows) key("preferences.brow", colors.brow);
}

}  // namespace etvr::ui
