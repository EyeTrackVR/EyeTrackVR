// CUI for the app's pages: scopes that close themselves, the app's look, and widgets CUI does not have.
// Ids: a widget's identity comes from its id or label and the scopes around it. In loops use an IdScope
#pragma once
#include <cui/cui.h>
#include <cui/cui_icons.h>

#include <cstdint>
#include <opencv2/core/mat.hpp>
#include <string>
#include <utility>
#include <vector>

#include "ui/icons.hpp"
#include "ui/theme.hpp"

namespace etvr::ui {

// Text for a widget: a literal or a string, also a temporary one
class Text {
public:
    constexpr Text(const char* text = "") : text_(text ? text : "") {}
    Text(const std::string& text) : text_(text.c_str()) {}
    const char* c_str() const { return text_; }
    bool empty() const { return !*text_; }

private:
    const char* text_;
};

// Closes what a *_begin function opened
class [[nodiscard]] Scope {
public:
    using End = void (*)(cui_ctx*);
    Scope(cui_ctx* ctx, End end) : ctx_(ctx), end_(end) {}
    Scope(Scope&& other) noexcept : ctx_(std::exchange(other.ctx_, nullptr)), end_(other.end_) {}
    Scope& operator=(Scope&&) = delete;
    ~Scope() {
        if (ctx_) end_(ctx_);
    }

private:
    cui_ctx* ctx_;
    End end_;
};

// One frame of the app: theme, fonts and the tooltip. Everything drawn goes inside it, after cui_begin_frame
class Frame {
public:
    Frame(cui_ctx* ctx, const theme::Style& style);
    Frame(const Frame&) = delete;
    ~Frame();

private:
    cui_ctx* ctx_;
};

// ---- Layout ----

Scope row(cui_ctx* ctx, const cui_box& box = {});  // children centred on the row's height
Scope column(cui_ctx* ctx, const cui_box& box = {});
Scope stack(cui_ctx* ctx, const cui_box& box = {});  // children on top of each other
Scope grid(cui_ctx* ctx, const cui_box& box);
Scope id_scope(cui_ctx* ctx, Text id);
Scope id_scope(cui_ctx* ctx, int id);
Scope enabled(cui_ctx* ctx, bool enabled);  // false: everything inside is grey and does nothing

struct SectionOpts {
    cui_size width = CUI_FILL;
    cui_size height = CUI_FIT;
    float gap = 8;
    float min_width = 0;
    const char* id = nullptr;
    float pad_x = 14, pad_y = 12;
};
// A bordered box with a title in the accent colour (ttk.LabelFrame). An empty title leaves only the box
Scope section(cui_ctx* ctx, Text title, const SectionOpts& opts = {});

struct PageOpts {
    float pad = 14;
    float side = 0;  // more room at the left and right
    float gap = 12;
    float max_width = 0;  // 0: as wide as the window
};
// The scrolling area a page's content goes in
Scope page(cui_ctx* ctx, const char* id, const PageOpts& opts = {});

struct FieldOpts {
    Text tooltip;
    float label_width = 0;  // 0: the label takes the space the control leaves
};
// A row with its label on the left; the control goes inside
Scope field(cui_ctx* ctx, Text label, const FieldOpts& opts = {});

void spacer(cui_ctx* ctx);  // takes the free space of a row or column
void gap(cui_ctx* ctx, float size);
void separator(cui_ctx* ctx);
// Keep the two groups of footer buttons on one line in longer languages.
inline bool small_footer(cui_ctx* ctx) { return cui_viewport_size(ctx).x < 780; }

// ---- Text ----

struct TextOpts {
    float size = 0;   // 0: the body size
    cui_color color{};  // unset: the text colour
    cui_text_align align = CUI_TEXT_START;
    bool bold = false;
    bool nowrap = false;  // one line, cut with an ellipsis
    bool tabular = false;  // digits of equal width, for numbers that change
    bool mono = false;
    cui_size width{};
    Text tooltip;
};
void text(cui_ctx* ctx, Text text, const TextOpts& opts = {});
void muted(cui_ctx* ctx, Text text, const TextOpts& opts = {});
void heading(cui_ctx* ctx, Text text, float size = 18);
void icon(cui_ctx* ctx, const char* glyph, float size = 16, cui_color color = {});
bool link(cui_ctx* ctx, Text label);  // true when clicked

// ---- Controls ----

// Help for the control before it, shown after a short rest of the pointer
void tooltip(cui_ctx* ctx, Text text);

enum class Look {
    Normal,
    Accent,  // the main action, or the page that is shown
    Danger,  // an action that cannot be undone
    Quiet,   // no background until the pointer is over it
};
struct ButtonOpts {
    Look look = Look::Normal;
    const char* icon = nullptr;
    bool enabled = true;
    bool busy = false;  // a spinner; clicks do nothing
    bool small = false;
    cui_size width{};
    const char* id = nullptr;  // for a label that changes or repeats
    Text tooltip;
};
bool button(cui_ctx* ctx, Text label, const ButtonOpts& opts = {});
bool icon_button(cui_ctx* ctx, const char* id, const char* glyph, const ButtonOpts& opts = {});
bool icon_button(cui_ctx* ctx, const char* id, icons::Drawn icon, const ButtonOpts& opts = {});

struct CheckOpts {
    bool enabled = true;
    const char* id = nullptr;
    Text tooltip;
    bool wrap = false;  // checkbox: fills the width, and a long label also wraps in Japanese and Chinese
};
bool checkbox(cui_ctx* ctx, Text label, bool& value, const CheckOpts& opts = {});
bool radio(cui_ctx* ctx, Text label, int& value, int option, const CheckOpts& opts = {});

struct SliderOpts {
    float step = 0;
    const char* format = "%.0f";  // printf, for the value on the right; nullptr hides it
    bool enabled = true;
    cui_size width = CUI_FILL;
    Text tooltip;
};
bool slider(cui_ctx* ctx, const char* id, float& value, float min, float max, const SliderOpts& opts = {});

struct Edit {
    bool changed = false;    // the text changed
    bool submitted = false;  // Return
    bool left = false;       // the field lost the keyboard
    bool done() const { return submitted || left; }
};
struct EntryOpts {
    Text placeholder;
    bool valid = true;  // false: a red border
    Text error;         // red text under the field
    bool enabled = true;
    bool read_only = false;
    bool password = false;
    bool focus = false;  // takes the keyboard when it appears
    cui_size width = CUI_FILL;
    size_t max_length = 1024;
    Text suffix;
    Text tooltip;
};
Edit entry(cui_ctx* ctx, const char* id, std::string& value, const EntryOpts& opts = {});
// Several lines
Edit text_area(cui_ctx* ctx, const char* id, std::string& value, float height, const EntryOpts& opts = {});
// Text to type, or to pick from a list. Picking counts as changed and submitted
Edit combo(cui_ctx* ctx, const char* id, std::string& value, const std::vector<std::string>& items, const EntryOpts& opts = {});

struct SelectOpts {
    Text placeholder;
    bool enabled = true;
    bool searchable = false;
    cui_size width = CUI_FILL;
    Text tooltip;
};
// index -1 shows the placeholder. True when another item was picked
bool select(cui_ctx* ctx, const char* id, const std::vector<std::string>& items, int& index, const SelectOpts& opts = {});

// Takes the keyboard from the control that has it. Call in a stack when a dialog opens: the button behind it would also hear Return
void drop_focus(cui_ctx* ctx);

// ---- Display ----

struct ImageOpts {
    float width = 0, height = 0;  // 0: from the other one and the picture's shape, or one point per pixel
    float radius = 0;
};
// A camera frame or other picture: grey, BGR or BGRA, 8 bits. It is only uploaded when version changes, so count frames
void image(cui_ctx* ctx, const char* id, const cv::Mat& picture, uint64_t version, const ImageOpts& opts = {});

// value 0 to 1; negative: busy, without an end in sight
void progress(cui_ctx* ctx, double value, float height = 6);
void spinner(cui_ctx* ctx, float size = 18);

}  // namespace etvr::ui
