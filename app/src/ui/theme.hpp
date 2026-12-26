// The app's colours and control sizes, on top of CUI's theme (ui_theme.py)
#pragma once
#include <cui/cui.h>

#include <optional>
#include <string>
#include <string_view>

#include "core/config.hpp"

namespace etvr::theme {

struct Palette {
    cui_color bg, fg, accent, on_accent, muted, surface, panel, border, grid, field;
    // Eye preview and status colours
    cui_color brow, gaze_dot, fail_bg, fail_fg, blink_point, blink_zone, wide_point, wide_zone, live, off_scale;
    cui_color tooltip_bg, tooltip_border, text_bg, text_fg, text_select, heading, danger;
};

// Dark or light, and the user's own colours on top
struct Style {
    bool light = false;
    std::optional<cui_color> background, text, accent;
    Style(bool light = false) : light(light) {}
    // A background of the user's own is light or dark by itself: the other colours then suit it
    explicit Style(const Settings& settings);
    bool own() const { return background || text || accent; }
};
std::optional<cui_color> parse_color(std::string_view text);  // "#rrggbb"
std::string color_text(cui_color color);
double contrast(cui_color a, cui_color b);  // WCAG, 1 to 21

// The theme's own colours
const Palette& palette(bool light);
// With the user's. Text and accent are moved away from a background they could not be seen on
Palette palette(const Style& style);
// What the frame that is drawn uses. UI thread only
const Palette& colors(cui_ctx* ctx);
bool is_light(cui_ctx* ctx);

// Sets the theme. Call at the start of every frame: CUI rebuilds its colours while a theme change animates
void apply(cui_ctx* ctx, const Style& style);

inline constexpr cui_accent kAccent = CUI_ACCENT_VIOLET;

}  // namespace etvr::theme
