// The app's colours and control sizes, on top of CUI's theme (ui_theme.py)
#pragma once
#include <cui/cui.h>

namespace etvr::theme {

struct Palette {
    cui_color bg, fg, accent, on_accent, muted, surface, panel, border, grid, field;
    // Eye preview and status colours
    cui_color brow, gaze_dot, fail_bg, fail_fg, blink_point, blink_zone, wide_point, wide_zone, live, off_scale;
    cui_color tooltip_bg, tooltip_border, text_bg, text_fg, text_select, heading, danger;
};

const Palette& palette(bool light);
// The colours of the theme that ctx shows
const Palette& colors(cui_ctx* ctx);
bool is_light(cui_ctx* ctx);

// Sets the theme. Call at the start of every frame: CUI rebuilds its colours while a theme change animates
void apply(cui_ctx* ctx, bool light);

inline constexpr cui_accent kAccent = CUI_ACCENT_VIOLET;

}  // namespace etvr::theme
