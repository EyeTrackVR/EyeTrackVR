#include "ui/theme.hpp"

#include <cstdint>

namespace etvr::theme {

namespace {

constexpr cui_color rgb(unsigned hex, float alpha = 1.0f) {
    return cui_color{static_cast<uint8_t>(hex >> 16 & 0xFF), static_cast<uint8_t>(hex >> 8 & 0xFF), static_cast<uint8_t>(hex & 0xFF),
                     static_cast<uint8_t>(alpha * 255.0f + 0.5f)};
}

constexpr Palette kDark{
    .bg = rgb(0x18171c),
    .fg = rgb(0xebe9f0),
    .accent = rgb(0xb5a0ee),
    .on_accent = rgb(0x18171c),
    .muted = rgb(0x9a98a2),
    .surface = rgb(0x211f27),
    .panel = rgb(0x2a2731),
    .border = rgb(0x3d3a47),
    .grid = rgb(0x36333f),
    .field = rgb(0x242328),
    .brow = rgb(0x8a78cf),
    .gaze_dot = rgb(0xf4f2ff),
    .fail_bg = rgb(0x3a2428),
    .fail_fg = rgb(0xff9aaa),
    .blink_point = rgb(0xff8a8a),
    .blink_zone = rgb(0x4a2a32),
    .wide_point = rgb(0x8ae0a0),
    .wide_zone = rgb(0x24402e),
    .live = rgb(0xffd84a),
    .off_scale = rgb(0x1d1b22),
    .tooltip_bg = rgb(0x24222a),
    .tooltip_border = rgb(0x3d3a47),
    .text_bg = rgb(0x211f27),
    .text_fg = rgb(0xdcd9e3),
    .text_select = rgb(0x4b3d8f),
    .heading = rgb(0xffffff),
    .danger = rgb(0xff8f8f),
};

constexpr Palette kLight{
    .bg = rgb(0xfaf9f7),
    .fg = rgb(0x1f1d26),
    .accent = rgb(0x6750c8),
    .on_accent = rgb(0xffffff),
    .muted = rgb(0x6b6873),
    .surface = rgb(0xefedf2),
    .panel = rgb(0xffffff),
    .border = rgb(0xcfcbd8),
    .grid = rgb(0xe2dfe8),
    .field = rgb(0xffffff),
    .brow = rgb(0x9a88e0),
    .gaze_dot = rgb(0x2b2540),
    .fail_bg = rgb(0xfbe4e6),
    .fail_fg = rgb(0xb3261e),
    .blink_point = rgb(0xc62828),
    .blink_zone = rgb(0xf6d9dc),
    .wide_point = rgb(0x2e7d32),
    .wide_zone = rgb(0xd8efdb),
    .live = rgb(0xb07d00),
    .off_scale = rgb(0xe7e4ec),
    .tooltip_bg = rgb(0xffffff),
    .tooltip_border = rgb(0xcfcbd8),
    .text_bg = rgb(0xffffff),
    .text_fg = rgb(0x1f1d26),
    .text_select = rgb(0xd6ccf5),
    .heading = rgb(0x1f1d26),
    .danger = rgb(0xc62828),
};

}  // namespace

const Palette& palette(bool light) { return light ? kLight : kDark; }
bool is_light(cui_ctx* ctx) { return cui_get_theme_mode(ctx) == CUI_THEME_LIGHT; }
const Palette& colors(cui_ctx* ctx) { return palette(is_light(ctx)); }

void apply(cui_ctx* ctx, bool light) {
    const cui_theme_mode mode = light ? CUI_THEME_LIGHT : CUI_THEME_DARK;
    if (cui_get_theme_mode(ctx) != mode) cui_set_theme(ctx, mode);
    if (cui_get_accent(ctx) != kAccent) cui_set_accent(ctx, kAccent);  // the neutral accent ignores the accent colour
    const Palette& p = palette(light);
    const unsigned ink = light ? 0x1f1d26 : 0xebe9f0;
    cui_theme& theme = *cui_theme_get(ctx);
    cui_color* c = theme.colors;
    c[CUI_TOKEN_BACKGROUND] = p.bg;
    c[CUI_TOKEN_SURFACE] = p.field;
    c[CUI_TOKEN_SURFACE_RAISED] = p.tooltip_bg;
    c[CUI_TOKEN_SURFACE_MUTED] = p.surface;
    c[CUI_TOKEN_FOREGROUND] = p.fg;
    c[CUI_TOKEN_TEXT_SECONDARY] = light ? rgb(0x4d4a56) : rgb(0xc3c0ca);
    c[CUI_TOKEN_TEXT_MUTED] = p.muted;
    c[CUI_TOKEN_BORDER] = p.border;
    c[CUI_TOKEN_BORDER_SUBTLE] = p.grid;
    c[CUI_TOKEN_BORDER_STRONG] = light ? rgb(0xbdb9c7) : rgb(0x4c4957);
    c[CUI_TOKEN_ACCENT] = p.accent;
    c[CUI_TOKEN_ACCENT_STRONG] = p.accent;
    c[CUI_TOKEN_ACCENT_SUBTLE] = light ? rgb(0x6750c8, 0.12f) : rgb(0xb5a0ee, 0.16f);
    c[CUI_TOKEN_ACCENT_FOREGROUND] = p.on_accent;
    c[CUI_TOKEN_SUCCESS] = p.wide_point;
    c[CUI_TOKEN_WARNING] = p.live;
    c[CUI_TOKEN_DANGER] = p.danger;
    c[CUI_TOKEN_INFO] = p.accent;
    c[CUI_TOKEN_CONTROL_ON] = p.accent;
    c[CUI_TOKEN_CONTROL_GLYPH] = p.on_accent;
    c[CUI_TOKEN_CONTROL_TRACK] = light ? rgb(0xcdc9d6) : rgb(0x4a4755);
    c[CUI_TOKEN_CONTROL_TRACK_HOVER] = light ? rgb(0xb9b4c6) : rgb(0x5a5667);
    c[CUI_TOKEN_CONTROL_THUMB] = light ? rgb(0xffffff) : rgb(0xf4f2ff);
    c[CUI_TOKEN_CONTROL_THUMB_ON] = p.on_accent;
    c[CUI_TOKEN_HOVER] = rgb(ink, 0.06f);
    c[CUI_TOKEN_ACTIVE] = rgb(ink, 0.10f);
    c[CUI_TOKEN_SCRIM] = rgb(0x000000, light ? 0.28f : 0.5f);
    c[CUI_TOKEN_FOCUS_RING] = light ? rgb(0x6750c8, 0.6f) : rgb(0xb5a0ee, 0.7f);
    c[CUI_TOKEN_SERIES_1] = p.accent;
    c[CUI_TOKEN_SERIES_2] = p.wide_point;
    c[CUI_TOKEN_SERIES_3] = p.live;
    c[CUI_TOKEN_SERIES_4] = p.blink_point;

    theme.radius_control = 6;
    theme.radius_panel = 9;
    theme.radius_surface = 10;
    theme.control_sm = 26;
    theme.control_md = 30;
    theme.control_lg = 36;
    theme.text_xs = 11;
    theme.text_sm = 12;
    theme.text_body = 13;
    theme.text_lg = 15;
    theme.heading[0] = 26;
    theme.heading[1] = 21;
    theme.heading[2] = 18;
    theme.heading[3] = 15;
}

}  // namespace etvr::theme
