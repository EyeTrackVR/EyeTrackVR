#include "ui/widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <opencv2/imgproc.hpp>
#include <string_view>

#include "core/i18n.hpp"
#include "ui/fonts.hpp"

namespace etvr::ui {

namespace {

constexpr float kTipDelay = 0.4f, kTipWidth = 320, kTipTextSize = 12;
constexpr cui_id kTipState = 0xE7F00002u, kTipFade = 0xE7F00003u;

struct Tip {
    cui_id anchor;         // the control under the pointer
    double since;          // when the pointer came to it
    bool pressed;          // hidden until the pointer leaves
    bool seen;             // the control was drawn in this frame
    const char* text;      // to show in this frame, else null
};

Tip& tip_state(cui_ctx* ctx) { return *static_cast<Tip*>(cui_state(ctx, kTipState, sizeof(Tip))); }

const char* joined(cui_ctx* ctx, const char* a, const char* b, const char* c = "") {
    const size_t la = std::strlen(a), lb = std::strlen(b), lc = std::strlen(c);
    char* out = static_cast<char*>(cui_frame_alloc(ctx, la + lb + lc + 1));
    std::memcpy(out, a, la);
    std::memcpy(out + la, b, lb);
    std::memcpy(out + la + lb, c, lc);
    return out;
}

const char* labelled(cui_ctx* ctx, Text label, const char* id) { return id ? joined(ctx, label.c_str(), "###", id) : label.c_str(); }

void close_id(cui_ctx* ctx) { cui_pop_id(ctx); }
void draw_text(cui_ctx* ctx, const char* text, const cui_text_opts& opts);

void draw_tip(cui_ctx* ctx, Tip& tip) {
    const float fade = cui_animate(ctx, kTipFade, tip.text ? 1.0f : 0.0f);
    if (!tip.text) return;
    constexpr float kPadX = 9, kPadY = 6, kMargin = 8, kDistance = 6;
    const cui_vec2 view = cui_viewport_size(ctx);
    const cui_rect anchor = cui_get_rect(ctx, tip.anchor);
    const float text_width = std::min(std::ceil(cui_measure_text(ctx, CUI_FONT_BODY, kTipTextSize, tip.text, -1).width) + 1, kTipWidth);
    const cui_id box_id = cui_make_id(ctx, "etvr-tooltip");
    const float height = cui_get_rect(ctx, box_id).h, width = text_width + 2 * kPadX + 2;
    float y = anchor.y + anchor.h + kDistance;
    if (y + height + kMargin > view.y && anchor.y - height - kDistance >= 0) y = anchor.y - height - kDistance;
    const float x = std::clamp(anchor.x, kMargin, std::max(kMargin, view.x - width - kMargin));
    cui_box place{.width = CUI_FILL, .height = CUI_FILL, .pad_top = std::max(y, 1.0f), .pad_left = x, .align = CUI_ALIGN_START};
    cui_box_begin(ctx, &place);
    const theme::Palette& p = theme::colors(ctx);
    // Its height is known from the second frame on
    cui_box box{.id = "etvr-tooltip", .width = CUI_PX(width), .pad_x = kPadX, .pad_y = kPadY, .bg = p.tooltip_bg,
                .border_color = p.tooltip_border, .border = 1, .radius = 6, .elevation = CUI_ELEVATION_RAISED,
                .opacity = height > 0 ? std::max(fade, 0.01f) : 0.01f};
    cui_box_begin(ctx, &box);
    cui_text_opts opts{.size = kTipTextSize, .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .line_height = 1.4f};
    draw_text(ctx, tip.text, opts);
    cui_box_end(ctx);
    cui_box_end(ctx);
    if (height <= 0) cui_request_redraw(ctx);
}

}  // namespace

Frame::Frame(cui_ctx* ctx, const theme::Style& style) : ctx_(ctx) {
    theme::apply(ctx, style);
    fonts::load(ctx, i18n::active_language());
    Tip& tip = tip_state(ctx);
    tip.text = nullptr;
    tip.seen = false;
    cui_box root{.dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL};
    cui_box_begin(ctx, &root);
}

Frame::~Frame() {
    Tip& tip = tip_state(ctx_);
    if (!tip.seen) tip.anchor = 0;
    draw_tip(ctx_, tip);
    cui_box_end(ctx_);
}

// ---- Layout ----

Scope row(cui_ctx* ctx, const cui_box& box) {
    cui_row_begin(ctx, &box);
    return {ctx, cui_box_end};
}

Scope column(cui_ctx* ctx, const cui_box& box) {
    cui_column_begin(ctx, &box);
    return {ctx, cui_box_end};
}

Scope stack(cui_ctx* ctx, const cui_box& box) {
    cui_box copy = box;
    copy.dir = CUI_STACK;
    cui_box_begin(ctx, &copy);
    return {ctx, cui_box_end};
}

Scope grid(cui_ctx* ctx, const cui_box& box) {
    cui_box copy = box;
    copy.dir = CUI_GRID;
    cui_box_begin(ctx, &copy);
    return {ctx, cui_box_end};
}

Scope id_scope(cui_ctx* ctx, Text id) {
    cui_push_id(ctx, id.c_str());
    return {ctx, close_id};
}

Scope id_scope(cui_ctx* ctx, int id) {
    cui_push_id_int(ctx, id);
    return {ctx, close_id};
}

Scope enabled(cui_ctx* ctx, bool enabled) {
    cui_push_disabled(ctx, !enabled);
    return {ctx, cui_pop_disabled};
}

Scope section(cui_ctx* ctx, Text title, const SectionOpts& opts) {
    cui_box box{.id = opts.id, .width = opts.width, .height = opts.height, .min_width = opts.min_width, .pad_x = opts.pad_x,
                .pad_y = opts.pad_y, .gap = opts.gap, .border_color = CUI_COLOR_BORDER_SUBTLE, .border = 1, .radius = 8};
    cui_column_begin(ctx, &box);
    if (!title.empty()) text(ctx, title, {.color = CUI_COLOR_ACCENT, .bold = true});
    return {ctx, cui_box_end};
}

Scope page(cui_ctx* ctx, const char* id, const PageOpts& opts) {
    cui_scroll_opts area{.id = id, .width = CUI_FILL, .height = CUI_FILL, .pad = opts.pad, .gap = opts.gap};
    cui_scroll_begin(ctx, &area);
    if (opts.max_width <= 0 && opts.side <= 0) return {ctx, cui_scroll_end};
    cui_box centre{.width = CUI_FILL, .pad_x = opts.side, .align = CUI_ALIGN_CENTER};
    cui_box_begin(ctx, &centre);
    cui_box content{.width = CUI_FILL, .max_width = opts.max_width, .gap = opts.gap};
    cui_box_begin(ctx, &content);
    return {ctx, [](cui_ctx* c) {
                cui_box_end(c);
                cui_box_end(c);
                cui_scroll_end(c);
            }};
}

Scope field(cui_ctx* ctx, Text label, const FieldOpts& opts) {
    cui_box box{.width = CUI_FILL, .min_height = cui_theme_get(ctx)->control_md, .gap = 12};
    cui_row_begin(ctx, &box);
    text(ctx, label, {.width = opts.label_width > 0 ? CUI_PX(opts.label_width) : CUI_FILL, .tooltip = opts.tooltip});
    return {ctx, cui_box_end};
}

void spacer(cui_ctx* ctx) { cui_spacer(ctx); }
void gap(cui_ctx* ctx, float size) { cui_gap(ctx, size); }

void separator(cui_ctx* ctx) {
    cui_box line{.width = CUI_FILL, .height = CUI_PX(1), .bg = CUI_COLOR_BORDER_SUBTLE};
    cui_box_begin(ctx, &line);
    cui_box_end(ctx);
}

// ---- Text ----

namespace {

char32_t next_char(const char*& p) {
    const auto byte = [&] { return static_cast<unsigned char>(*p); };
    const unsigned char first = byte();
    p++;
    if (first < 0x80) return first;
    char32_t c = first >= 0xF0 ? first & 0x07 : first >= 0xE0 ? first & 0x0F : first & 0x1F;
    for (; (byte() & 0xC0) == 0x80; p++) c = c << 6 | (byte() & 0x3F);
    return c;
}

// Kana, Han and their punctuation: written without spaces
bool is_spaceless(char32_t c) { return (c >= 0x3000 && c < 0xA000) || (c >= 0xF900 && c < 0xFB00) || (c >= 0xFF00 && c < 0xFFF0); }
bool one_of(char32_t c, std::u32string_view set) { return set.find(c) != std::u32string_view::npos; }

bool has_spaceless(const char* text) {
    while (*text)
        if (is_spaceless(next_char(text))) return true;
    return false;
}

// Japanese and Chinese lines may break between most characters. CUI only looks for spaces, and wants room for the longest run
// without one, so the text goes into a wrapping row in small pieces
void spaceless_text(cui_ctx* ctx, const char* text, const cui_text_opts& opts) {
    constexpr int kPiece = 3;  // characters
    const cui_justify justify = opts.align == CUI_TEXT_CENTER ? CUI_JUSTIFY_CENTER : opts.align == CUI_TEXT_RIGHT ? CUI_JUSTIFY_END : CUI_JUSTIFY_START;
    cui_text_opts piece = opts;
    piece.width = {};
    piece.nowrap = true;
    const cui_box lines{.width = opts.width};
    cui_column_begin(ctx, &lines);
    while (*text) {
        const cui_box line{.width = CUI_FILL, .wrap = true, .justify = justify};
        cui_row_begin(ctx, &line);
        if (*text == '\n') cui_text_ex(ctx, " ", &piece);
        while (*text && *text != '\n') {
            const char* end = text;
            for (int count = 1;; count++) {
                const char32_t c = next_char(end);
                if (!*end || *end == '\n') break;
                const char* after = end;
                const char32_t next = next_char(after);
                if (one_of(c, U"([（「『【〈《〔［｛") || one_of(next, U")]、。，．・：；？！）」』】〉》〕］｝ー々ぁぃぅぇぉっゃゅょァィゥェォッャュョ…%")) continue;
                if (c == ' ' || (is_spaceless(c) != is_spaceless(next) && next != ' ')) break;
                if (is_spaceless(c) && is_spaceless(next) && count >= kPiece) break;
            }
            const size_t size = static_cast<size_t>(end - text);
            char* copy = static_cast<char*>(cui_frame_alloc(ctx, size + 1));
            std::memcpy(copy, text, size);
            cui_text_ex(ctx, copy, &piece);
            text = end;
        }
        cui_box_end(ctx);
        if (*text) text++;
    }
    cui_box_end(ctx);
}

void draw_text(cui_ctx* ctx, const char* text, const cui_text_opts& opts) {
    if (!opts.nowrap && opts.width.kind != CUI_SIZE_FIT && has_spaceless(text))
        spaceless_text(ctx, text, opts);
    else
        cui_text_ex(ctx, text, &opts);
}

}  // namespace

void text(cui_ctx* ctx, Text text, const TextOpts& opts) {
    const cui_text_opts o{.font = opts.mono ? CUI_FONT_MONO : opts.bold ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                          .size = opts.size,
                          .color = opts.color,
                          .align = opts.align,
                          .nowrap = opts.nowrap,
                          .tabular = opts.tabular,
                          .width = opts.width,
                          .line_height = 1.38f};
    if (opts.tooltip.empty()) {
        draw_text(ctx, text.c_str(), o);
        return;
    }
    // Text does not react to the pointer; a clear area under it does
    cui_box box{.dir = CUI_STACK, .width = opts.width};
    cui_box_begin(ctx, &box);
    cui_canvas(ctx, joined(ctx, "tip:", text.c_str()), CUI_FILL, CUI_FILL, [](cui_ctx*, cui_rect, void*) {}, nullptr, 0);
    tooltip(ctx, opts.tooltip);
    draw_text(ctx, text.c_str(), o);
    cui_box_end(ctx);
}

void muted(cui_ctx* ctx, Text text, const TextOpts& opts) {
    TextOpts o = opts;
    o.color = CUI_COLOR_TEXT_MUTED;
    if (o.size <= 0) o.size = 12;
    ui::text(ctx, text, o);
}

void heading(cui_ctx* ctx, Text text, float size) { ui::text(ctx, text, {.size = size, .color = theme::colors(ctx).heading, .bold = true}); }

void icon(cui_ctx* ctx, const char* glyph, float size, cui_color color) { cui_icon(ctx, glyph, size, color); }

bool link(cui_ctx* ctx, Text label) { return cui_link(ctx, label.c_str()); }

// ---- Controls ----

void tooltip(cui_ctx* ctx, Text text) {
    const cui_id id = cui_last_id(ctx);
    if (!id || text.empty()) return;
    Tip& tip = tip_state(ctx);
    bool hovered = cui_last_hovered(ctx);
    if (!hovered && cui_is_disabled(ctx)) {  // help also explains what is greyed out
        const cui_rect r = cui_last_rect(ctx);
        const cui_vec2 mouse = cui_mouse_pos(ctx);
        hovered = mouse.x >= r.x && mouse.x < r.x + r.w && mouse.y >= r.y && mouse.y < r.y + r.h;
    }
    if (!hovered) return;
    if (tip.anchor != id) {
        tip.anchor = id;
        tip.since = cui_time(ctx);
        tip.pressed = false;
    }
    tip.seen = true;
    if (cui_mouse_down(ctx, CUI_MOUSE_LEFT)) tip.pressed = true;
    if (tip.pressed) return;
    const double rested = cui_time(ctx) - tip.since;
    if (rested >= kTipDelay)
        tip.text = cui_frame_strdup(ctx, text.c_str());
    else
        cui_request_wakeup(ctx, static_cast<float>(kTipDelay - rested) + 0.01f);
}

namespace {

// The tooltip of a control that opts may have disabled
void tooltip_for(cui_ctx* ctx, Text text, bool enabled) {
    if (text.empty()) return;
    cui_push_disabled(ctx, !enabled);
    tooltip(ctx, text);
    cui_pop_disabled(ctx);
}

cui_button_opts button_opts(cui_ctx* ctx, const ButtonOpts& opts) {
    cui_button_opts o{.variant = CUI_BUTTON_SECONDARY, .size = opts.small ? CUI_SIZE_SM : CUI_SIZE_MD, .icon = opts.icon,
                      .disabled = !opts.enabled || opts.busy, .loading = opts.busy, .width = opts.width};
    if (theme::is_light(ctx)) o.variant = CUI_BUTTON_OUTLINE;
    if (opts.look == Look::Accent) o.variant = CUI_BUTTON_PRIMARY;
    if (opts.look == Look::Quiet) o.variant = CUI_BUTTON_GHOST;
    if (opts.look == Look::Danger) o.color = CUI_COLOR_DANGER;
    return o;
}

struct DrawnButton {
    icons::Drawn icon;
    cui_id id;
    bool accent, quiet, hovered, pressed;
    float size;
};

void paint_drawn_button(cui_ctx* ctx, cui_rect rect, void* user) {
    const auto& b = *static_cast<const DrawnButton*>(user);
    const cui_color fg = cui_token_color(ctx, b.accent ? CUI_TOKEN_ACCENT_FOREGROUND : CUI_TOKEN_FOREGROUND);
    const float dim = cui_is_disabled(ctx) ? 0.45f : 1.0f;
    const cui_corners corners = CUI_CORNERS(cui_theme_get(ctx)->radius_control);
    const bool light = theme::is_light(ctx);
    const theme::Palette& p = theme::colors(ctx);
    cui_color bg;
    if (b.accent)
        bg = cui_mix(p.accent, p.bg, b.pressed ? 0.06f : b.hovered ? 0.14f : 0.0f);
    else if (b.quiet || light)
        bg = b.pressed ? cui_token_color(ctx, CUI_TOKEN_ACTIVE) : b.hovered ? cui_token_color(ctx, CUI_TOKEN_HOVER) : CUI_TRANSPARENT;
    else
        bg = cui_alpha(fg, b.pressed ? 0.13f : b.hovered ? 0.10f : 0.065f);
    bg = cui_alpha(bg, dim);
    if (light && !b.accent && !b.quiet) {
        const cui_color edge = cui_mix(p.border, cui_token_color(ctx, CUI_TOKEN_BORDER_STRONG), b.hovered ? 1.0f : 0.35f);
        cui_draw_rect_border(ctx, rect, corners, bg, cui_alpha(edge, dim), 1);
    } else {
        cui_draw_rect(ctx, rect, corners, bg);
    }
    if (cui_focus_visible(ctx, b.id))
        cui_draw_rect_border(ctx, {rect.x + 2, rect.y + 2, rect.w - 4, rect.h - 4}, CUI_CORNERS(cui_theme_get(ctx)->radius_control - 2),
                             CUI_TRANSPARENT, b.accent ? p.on_accent : p.accent, 2);
    icons::draw(ctx, b.icon, rect, b.size, cui_alpha(fg, dim));
}

}  // namespace

bool button(cui_ctx* ctx, Text label, const ButtonOpts& opts) {
    const cui_button_opts o = button_opts(ctx, opts);
    const bool clicked = cui_button_ex(ctx, labelled(ctx, label, opts.id), &o);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return clicked;
}

bool icon_button(cui_ctx* ctx, const char* id, const char* glyph, const ButtonOpts& opts) {
    const cui_button_opts o = button_opts(ctx, opts);
    cui_push_id(ctx, id);
    const bool clicked = cui_icon_button_ex(ctx, glyph, &o);
    cui_pop_id(ctx);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return clicked;
}

bool icon_button(cui_ctx* ctx, const char* id, icons::Drawn icon, const ButtonOpts& opts) {
    const cui_theme& t = *cui_theme_get(ctx);
    const float side = opts.small ? t.control_sm : t.control_md;
    cui_push_disabled(ctx, !opts.enabled || opts.busy);
    auto& look = *static_cast<DrawnButton*>(cui_frame_alloc(ctx, sizeof(DrawnButton)));  // painted at the end of the frame
    const cui_canvas_opts focusable{.focusable = true};
    const cui_size width = opts.width.kind == CUI_SIZE_FIT ? CUI_PX(side) : opts.width;
    const cui_canvas_result result = cui_canvas_ex(ctx, id, width, CUI_PX(side), paint_drawn_button, &look, 0, &focusable);
    look = {.icon = icon,
            .id = cui_last_id(ctx),
            .accent = opts.look == Look::Accent,
            .quiet = opts.look == Look::Quiet,
            .hovered = result.hovered,
            .pressed = result.pressed && result.hovered,
            .size = opts.small ? 14.0f : 16.0f};
    cui_pop_disabled(ctx);
    if (result.hovered) cui_set_cursor(ctx, CUI_CURSOR_HAND);
    tooltip_for(ctx, opts.tooltip, opts.enabled && !opts.busy);
    return result.clicked;
}

bool checkbox(cui_ctx* ctx, Text label, bool& value, const CheckOpts& opts) {
    const cui_check_opts o{.disabled = !opts.enabled};
    if (opts.wrap && has_spaceless(label.c_str())) {
        const auto line = row(ctx, {.width = CUI_FILL, .gap = 10});
        bool changed = cui_checkbox_ex(ctx, joined(ctx, "###", opts.id ? opts.id : label.c_str()), &value, &o);
        tooltip_for(ctx, opts.tooltip, opts.enabled);
        const auto area = stack(ctx, {.width = CUI_FILL});
        const auto on = ui::enabled(ctx, opts.enabled);
        const auto nothing = [](cui_ctx*, cui_rect, void*) {};
        if (cui_canvas(ctx, joined(ctx, "label:", opts.id ? opts.id : label.c_str()), CUI_FILL, CUI_FILL, nothing, nullptr, 0).clicked) {
            value = !value;
            changed = true;
        }
        tooltip(ctx, opts.tooltip);
        text(ctx, label, {.color = cui_is_disabled(ctx) ? CUI_COLOR_TEXT_MUTED : cui_color{}, .width = CUI_FILL});
        return changed;
    }
    const bool changed = cui_checkbox_ex(ctx, labelled(ctx, label, opts.id), &value, &o);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return changed;
}

bool radio(cui_ctx* ctx, Text label, int& value, int option, const CheckOpts& opts) {
    const cui_check_opts o{.disabled = !opts.enabled};
    const bool changed = cui_radio_ex(ctx, labelled(ctx, label, opts.id), &value, option, &o);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return changed;
}

bool slider(cui_ctx* ctx, const char* id, float& value, float min, float max, const SliderOpts& opts) {
    cui_box box{.width = opts.width, .gap = 10};
    cui_row_begin(ctx, &box);
    const cui_slider_opts o{.step = opts.step, .disabled = !opts.enabled, .width = CUI_FILL};
    const bool changed = cui_slider_ex(ctx, joined(ctx, "##", id), &value, min, max, &o);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    if (opts.format) {
        const float size = cui_theme_get(ctx)->text_body;
        float width = 0;
        char number[48];
        for (const float v : {min, max}) {  // as wide as the widest value, so the track does not move
            std::snprintf(number, sizeof number, opts.format, static_cast<double>(v));
            width = std::max(width, cui_measure_text(ctx, CUI_FONT_BODY, size, number, -1).width);
        }
        std::snprintf(number, sizeof number, opts.format, static_cast<double>(value));
        text(ctx, number,
             {.color = opts.enabled && !cui_is_disabled(ctx) ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED,
              .align = CUI_TEXT_RIGHT,
              .nowrap = true,
              .tabular = true,
              .width = CUI_PX(std::ceil(width) + 6)});
    }
    cui_box_end(ctx);
    return changed;
}

namespace {

using InputFn = int (*)(cui_ctx*, const char*, char*, size_t, const cui_input_opts*);

Edit edit(cui_ctx* ctx, const char* id, std::string& value, const EntryOpts& opts, InputFn input, float height, const char* suffix) {
    const size_t capacity = std::max(opts.max_length, value.size()) + 1;
    char* buffer = static_cast<char*>(cui_frame_alloc(ctx, capacity));
    std::memcpy(buffer, value.data(), value.size());
    const cui_input_opts o{.placeholder = opts.placeholder.empty() ? nullptr : cui_frame_strdup(ctx, opts.placeholder.c_str()),
                           .error = opts.error.empty() ? nullptr : opts.error.c_str(),
                           .password = opts.password,
                           .disabled = !opts.enabled,
                           .autofocus = opts.focus,
                           .read_only = opts.read_only,
                           .width = opts.width,
                           .height = height,
                           .suffix = suffix};
    cui_color* colors = cui_theme_get(ctx)->colors;
    const cui_color border = colors[CUI_TOKEN_BORDER_STRONG], accent = colors[CUI_TOKEN_ACCENT];
    if (!opts.valid) colors[CUI_TOKEN_BORDER_STRONG] = colors[CUI_TOKEN_ACCENT] = colors[CUI_TOKEN_DANGER];
    const int flags = input(ctx, id, buffer, capacity, &o);
    colors[CUI_TOKEN_BORDER_STRONG] = border;
    colors[CUI_TOKEN_ACCENT] = accent;
    if (flags & CUI_CHANGED) value = buffer;
    return {(flags & CUI_CHANGED) != 0, (flags & CUI_SUBMITTED) != 0, (flags & CUI_BLURRED) != 0};
}

}  // namespace

Edit entry(cui_ctx* ctx, const char* id, std::string& value, const EntryOpts& opts) {
    const Edit result = edit(ctx, id, value, opts, cui_input_ex, 0, opts.suffix.empty() ? nullptr : opts.suffix.c_str());
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return result;
}

Edit text_area(cui_ctx* ctx, const char* id, std::string& value, float height, const EntryOpts& opts) {
    const Edit result = edit(ctx, id, value, opts, cui_textarea_ex, height, nullptr);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return result;
}

Edit combo(cui_ctx* ctx, const char* id, std::string& value, const std::vector<std::string>& items, const EntryOpts& opts) {
    cui_push_id(ctx, id);
    const cui_box box{.id = "box", .dir = CUI_STACK, .width = opts.width};
    const cui_id box_id = cui_box_begin(ctx, &box);
    EntryOpts field = opts;
    field.width = CUI_FILL;
    Edit result = edit(ctx, "text", value, field, cui_input_ex, 0, "    ");  // room for the arrow
    tooltip_for(ctx, opts.tooltip, opts.enabled);

    const float height = cui_theme_get(ctx)->control_md;
    const cui_box over{.dir = CUI_ROW, .width = CUI_FILL, .height = CUI_PX(height), .pad_right = 2, .justify = CUI_JUSTIFY_END};
    cui_box_begin(ctx, &over);
    const cui_button_opts arrow{.variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM, .disabled = !opts.enabled || items.empty(),
                                .color = CUI_COLOR_TEXT_MUTED};
    if (cui_icon_button_ex(ctx, CUI_ICON_CHEVRON_DOWN, &arrow)) cui_popover_toggle(ctx, "list");
    // Anchored to the arrow, whose right edge is almost the field's
    const cui_popover_opts list{.placement = CUI_PLACE_BOTTOM_END, .width = cui_get_rect(ctx, box_id).w, .pad = 5, .gap = 1};
    if (cui_popover_begin(ctx, "list", &list)) {
        cui_box scroll{.id = "items", .width = CUI_FILL, .max_height = 300, .scroll_y = true};
        cui_box_begin(ctx, &scroll);
        for (size_t i = 0; i < items.size(); i++) {
            cui_push_id_int(ctx, static_cast<int>(i));
            const cui_menu_item_opts item{.checked = items[i] == value};
            if (cui_menu_item_ex(ctx, items[i].c_str(), &item)) {
                value = items[i];
                result.changed = result.submitted = true;
            }
            cui_pop_id(ctx);
        }
        cui_box_end(ctx);
        cui_popover_end(ctx);
    }
    cui_box_end(ctx);
    cui_box_end(ctx);
    cui_pop_id(ctx);
    return result;
}

bool select(cui_ctx* ctx, const char* id, const std::vector<std::string>& items, int& index, const SelectOpts& opts) {
    auto* names = static_cast<const char**>(cui_frame_alloc(ctx, (items.size() + 1) * sizeof(const char*)));
    for (size_t i = 0; i < items.size(); i++) names[i] = items[i].c_str();
    const cui_select_opts o{.placeholder = opts.placeholder.c_str(), .searchable = opts.searchable, .disabled = !opts.enabled, .width = opts.width};
    const bool changed = cui_select_ex(ctx, id, names, static_cast<int>(items.size()), &index, &o);
    tooltip_for(ctx, opts.tooltip, opts.enabled);
    return changed;
}

void drop_focus(cui_ctx* ctx) {
    if (!cui_focused_id(ctx)) return;
    // The focus goes to an area that is gone in the next frame, and with it
    const cui_canvas_opts opts{.focusable = true, .component_input = true};
    cui_canvas_ex(ctx, "drop-focus", CUI_PX(0), CUI_PX(0), [](cui_ctx*, cui_rect, void*) {}, nullptr, 0, &opts);
    cui_request_component_focus(ctx, cui_last_id(ctx));
}

// ---- Display ----

namespace {

// Lives in CUI's storage and goes when the picture is no longer drawn
struct Picture {
    cui_texture texture;
    int width, height;
    uint64_t version;
};

void free_picture(cui_ctx* ctx, void* data) { cui_image_destroy(ctx, static_cast<Picture*>(data)->texture); }

const cv::Mat& to_rgba(const cv::Mat& picture) {
    static cv::Mat rgba;  // reused, UI thread only
    const int channels = picture.channels();
    cv::cvtColor(picture, rgba, channels == 1 ? cv::COLOR_GRAY2RGBA : channels == 3 ? cv::COLOR_BGR2RGBA : cv::COLOR_BGRA2RGBA);
    return rgba;
}

}  // namespace

void image(cui_ctx* ctx, const char* id, const cv::Mat& picture, uint64_t version, const ImageOpts& opts) {
    if (picture.empty() || picture.depth() != CV_8U) return;
    const cui_id key = cui_make_id(ctx, id);
    auto& shown = *static_cast<Picture*>(cui_state(ctx, key, sizeof(Picture)));
    const bool resized = shown.width != picture.cols || shown.height != picture.rows;
    if (!shown.texture || resized) {
        cui_state_on_free(ctx, key, free_picture);
        if (shown.texture) cui_image_destroy(ctx, shown.texture);
        shown = {cui_image_create(ctx, picture.cols, picture.rows, to_rgba(picture).data), picture.cols, picture.rows, version};
    } else if (shown.version != version) {
        const cv::Mat& rgba = to_rgba(picture);
        cui_image_update(ctx, shown.texture, 0, 0, rgba.cols, rgba.rows, rgba.data, static_cast<int>(rgba.step));
        shown.version = version;
    }
    const float shape = static_cast<float>(picture.cols) / static_cast<float>(picture.rows);
    float width = opts.width, height = opts.height;
    if (width <= 0 && height <= 0) width = static_cast<float>(picture.cols);
    if (width <= 0) width = height * shape;
    if (height <= 0) height = width / shape;
    const cui_image_opts o{.width = CUI_PX(width), .height = CUI_PX(height), .radius = opts.radius};
    cui_image_ex(ctx, shown.texture, &o);
}

void progress(cui_ctx* ctx, double value, float height) {
    const cui_progress_opts o{.indeterminate = value < 0, .tone = CUI_TONE_ACCENT, .height = height, .width = CUI_FILL};
    cui_progress_ex(ctx, static_cast<float>(std::clamp(value, 0.0, 1.0)), &o);
}

void spinner(cui_ctx* ctx, float size) {
    const cui_spinner_opts o{.color = CUI_COLOR_ACCENT};
    cui_spinner_ex(ctx, size, &o);
}

}  // namespace etvr::ui
