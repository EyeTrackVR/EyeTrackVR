#include "ui/theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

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

namespace {

constexpr cui_color kWhite = rgb(0xffffff), kBlack = rgb(0x000000);

double luminance(cui_color c) {
    const auto linear = [](uint8_t v) {
        const double s = v / 255.0;
        return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(c.r) + 0.7152 * linear(c.g) + 0.0722 * linear(c.b);
}

cui_color faded(cui_color color, float alpha) {
    color.a = static_cast<uint8_t>(alpha * 255.0f + 0.5f);
    return color;
}

cui_color readable(cui_color color, cui_color on, double least) {
    const cui_color away = contrast(kWhite, on) > contrast(kBlack, on) ? kWhite : kBlack;
    cui_color out = color;
    for (int i = 1; contrast(out, on) < least && i <= 10; i++) out = cui_mix(color, away, static_cast<float>(i) / 10);
    return out;
}

// Turns a grey of the theme into one between the user's background and text, as far from both as it was
class Greys {
public:
    Greys(const Palette& base, cui_color bg, cui_color fg) : dark_(lightness(base.bg)), span_(lightness(base.fg) - dark_), bg_(bg), fg_(fg) {}
    cui_color operator()(cui_color grey) const {
        const double at = (lightness(grey) - dark_) / span_;
        if (at < 0) return cui_mix(bg_, luminance(bg_) > 0.18 ? kWhite : kBlack, 0.4f);  // beyond the background
        return cui_mix(bg_, fg_, static_cast<float>(std::min(at, 1.0)));
    }

private:
    static double lightness(cui_color c) { return std::cbrt(luminance(c)); }
    double dark_, span_;
    cui_color bg_, fg_;
};

Palette shown = kDark;  // of the last apply()

}  // namespace

std::optional<cui_color> parse_color(std::string_view text) {
    if (text.size() != 7 || text[0] != '#') return std::nullopt;
    unsigned value = 0;
    for (const char c : text.substr(1)) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return std::nullopt;
        value = value * 16 + static_cast<unsigned>(digit);
    }
    return rgb(value);
}

std::string color_text(cui_color color) {
    char text[8];
    std::snprintf(text, sizeof text, "#%02x%02x%02x", color.r, color.g, color.b);
    return text;
}

double contrast(cui_color a, cui_color b) {
    const double x = luminance(a) + 0.05, y = luminance(b) + 0.05;
    return std::max(x, y) / std::min(x, y);
}

Style::Style(const Settings& settings)
    : light(settings.gui_light_mode), background(parse_color(settings.gui_color_background)), text(parse_color(settings.gui_color_text)),
      accent(parse_color(settings.gui_color_accent)) {
    if (background) light = contrast(kBlack, *background) > contrast(kWhite, *background);
}

const Palette& palette(bool light) { return light ? kLight : kDark; }

Palette palette(const Style& style) {
    const Palette& base = palette(style.light);
    Palette p = base;
    if (style.background || style.text) {
        p.bg = style.background.value_or(base.bg);
        p.fg = readable(style.text.value_or(base.fg), p.bg, 4.5);
        const Greys grey(base, p.bg, p.fg);
        for (cui_color Palette::*c : {&Palette::muted, &Palette::surface, &Palette::panel, &Palette::border, &Palette::grid, &Palette::field,
                                      &Palette::gaze_dot, &Palette::off_scale, &Palette::tooltip_bg, &Palette::tooltip_border,
                                      &Palette::text_bg, &Palette::text_fg, &Palette::heading})
            p.*c = grey(base.*c);
        p.muted = readable(p.muted, p.bg, 3);
    }
    if (style.accent || style.background) {
        p.accent = readable(style.accent.value_or(base.accent), p.bg, 3);
        p.on_accent = contrast(kDark.bg, p.accent) > contrast(kWhite, p.accent) ? kDark.bg : kWhite;
        p.brow = cui_mix(p.accent, p.bg, 0.25f);
        p.text_select = cui_mix(p.accent, p.bg, 0.6f);
    }
    return p;
}

bool is_light(cui_ctx* ctx) { return cui_get_theme_mode(ctx) == CUI_THEME_LIGHT; }
const Palette& colors(cui_ctx*) { return shown; }

void apply(cui_ctx* ctx, const Style& style) {
    const bool light = style.light;
    const cui_theme_mode mode = light ? CUI_THEME_LIGHT : CUI_THEME_DARK;
    if (cui_get_theme_mode(ctx) != mode) cui_set_theme(ctx, mode);
    if (cui_get_accent(ctx) != kAccent) cui_set_accent(ctx, kAccent);  // the neutral accent ignores the accent colour
    shown = style.own() ? palette(style) : palette(light);
    const Palette& p = shown;
    const Greys greys(palette(light), p.bg, p.fg);
    const bool own_greys = style.background || style.text;
    const auto grey = [&](unsigned dark_hex, unsigned light_hex) {
        const cui_color c = rgb(light ? light_hex : dark_hex);
        return own_greys ? greys(c) : c;
    };
    cui_theme& theme = *cui_theme_get(ctx);
    cui_color* c = theme.colors;
    c[CUI_TOKEN_BACKGROUND] = p.bg;
    c[CUI_TOKEN_SURFACE] = p.field;
    c[CUI_TOKEN_SURFACE_RAISED] = p.tooltip_bg;
    c[CUI_TOKEN_SURFACE_MUTED] = p.surface;
    c[CUI_TOKEN_FOREGROUND] = p.fg;
    c[CUI_TOKEN_TEXT_SECONDARY] = grey(0xc3c0ca, 0x4d4a56);
    c[CUI_TOKEN_TEXT_MUTED] = p.muted;
    c[CUI_TOKEN_BORDER] = p.border;
    c[CUI_TOKEN_BORDER_SUBTLE] = p.grid;
    c[CUI_TOKEN_BORDER_STRONG] = grey(0x4c4957, 0xbdb9c7);
    c[CUI_TOKEN_ACCENT] = p.accent;
    c[CUI_TOKEN_ACCENT_STRONG] = p.accent;
    c[CUI_TOKEN_ACCENT_SUBTLE] = faded(p.accent, light ? 0.12f : 0.16f);
    c[CUI_TOKEN_ACCENT_FOREGROUND] = p.on_accent;
    c[CUI_TOKEN_SUCCESS] = p.wide_point;
    c[CUI_TOKEN_WARNING] = p.live;
    c[CUI_TOKEN_DANGER] = p.danger;
    c[CUI_TOKEN_INFO] = p.accent;
    c[CUI_TOKEN_CONTROL_ON] = p.accent;
    c[CUI_TOKEN_CONTROL_GLYPH] = p.on_accent;
    c[CUI_TOKEN_CONTROL_TRACK] = grey(0x4a4755, 0xcdc9d6);
    c[CUI_TOKEN_CONTROL_TRACK_HOVER] = grey(0x5a5667, 0xb9b4c6);
    c[CUI_TOKEN_CONTROL_THUMB] = grey(0xf4f2ff, 0xffffff);
    c[CUI_TOKEN_CONTROL_THUMB_ON] = p.on_accent;
    c[CUI_TOKEN_HOVER] = faded(p.fg, 0.06f);
    c[CUI_TOKEN_ACTIVE] = faded(p.fg, 0.10f);
    c[CUI_TOKEN_SCRIM] = rgb(0x000000, light ? 0.28f : 0.5f);
    c[CUI_TOKEN_FOCUS_RING] = faded(p.accent, light ? 0.6f : 0.7f);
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
