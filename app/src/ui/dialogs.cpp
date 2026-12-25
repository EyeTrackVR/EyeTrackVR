#include "ui/dialogs.hpp"

#include <cui/cui_icons.h>

#include <algorithm>
#include <deque>
#include <utility>

#include "core/i18n.hpp"
#include "core/ui_thread.hpp"
#include "ui/widgets.hpp"

namespace etvr::dialogs {

namespace {

using Answer = std::optional<bool>;

struct Dialog {
    std::string title, message;
    std::string no;  // empty: one button
    std::string yes;
    bool confirm = false;      // the warning layout
    bool accent = true;        // highlight yes
    bool default_yes = true;   // what Return answers
    Answer closed = false;     // what Escape answers
    std::function<void(Answer)> answer;
    int id = 0;
    bool open = true;
    bool shown = false;
};

// UI thread only
std::deque<Dialog> queue;
int next_id = 0;

void ask(Dialog dialog) {
    ui_thread::post([dialog = std::move(dialog)]() mutable {
        dialog.id = ++next_id;
        queue.push_back(std::move(dialog));
    });
}

// Wider than usual when the buttons' texts would be cut
float dialog_width(cui_ctx* ctx, const Dialog& dialog) {
    constexpr float kWidth = 420, kTextSize = 14, kAroundButtons = 56, kAroundText = 32;
    float buttons = kAroundButtons;
    for (const std::string& label : {dialog.no, dialog.yes})
        if (!label.empty()) buttons += cui_measure_text(ctx, CUI_FONT_MEDIUM, kTextSize, label.c_str(), -1).width + kAroundText;
    return std::max(kWidth, std::min(buttons, cui_viewport_size(ctx).x - 40));
}

void draw_message(cui_ctx* ctx, const Dialog& dialog) {
    const auto message = [&] {
        ui::text(ctx, dialog.message, {.color = dialog.confirm ? CUI_COLOR_TEXT_MUTED : cui_color{}, .width = CUI_FILL});
    };
    // Room for the title, the buttons and the edges; a longer message scrolls
    const float most = cui_viewport_size(ctx).y - 190;
    const cui_box area{.id = "message", .width = CUI_FILL, .max_height = most > 80 ? most : 80, .scroll_y = true};
    cui_box_begin(ctx, &area);
    message();
    cui_box_end(ctx);
}

// Null while no button was pressed
std::optional<Answer> draw_buttons(cui_ctx* ctx, const Dialog& dialog) {
    std::optional<Answer> pressed;
    cui_dialog_footer_begin(ctx);
    if (!dialog.no.empty() && ui::button(ctx, dialog.no, {.id = "no"})) pressed = Answer(false);
    const ui::Look look = dialog.confirm ? ui::Look::Danger : dialog.accent ? ui::Look::Accent : ui::Look::Normal;
    if (ui::button(ctx, dialog.yes, {.look = look, .id = "yes"})) pressed = Answer(true);
    cui_dialog_footer_end(ctx);
    return pressed;
}

}  // namespace

void ask_yes_no(std::string title, std::string message, std::function<void(bool yes)> answer, bool destructive) {
    ask({.title = std::move(title),
         .message = std::move(message),
         .no = tr("dialog.no"),
         .yes = tr("dialog.yes"),
         .accent = !destructive,
         .default_yes = !destructive,
         .answer = [answer = std::move(answer)](Answer a) {
             if (answer) answer(a.value_or(false));
         }});
}

void ask_yes_no_later(std::string title, std::string message, std::function<void(std::optional<bool>)> answer, std::string yes,
                      std::string no) {
    ask({.title = std::move(title),
         .message = std::move(message),
         .no = no.empty() ? tr("dialog.no") : std::move(no),
         .yes = yes.empty() ? tr("dialog.yes") : std::move(yes),
         .closed = std::nullopt,
         .answer = std::move(answer)});
}

void ask_confirm(std::string heading, std::string message, std::string confirm, std::function<void(bool confirmed)> answer) {
    ask({.title = std::move(heading),
         .message = std::move(message),
         .no = tr("dialog.cancel"),
         .yes = std::move(confirm),
         .confirm = true,
         .default_yes = false,
         .answer = [answer = std::move(answer)](Answer a) {
             if (answer) answer(a.value_or(false));
         }});
}

void show_info(std::string title, std::string message, std::function<void()> closed) {
    ask({.title = std::move(title), .message = std::move(message), .yes = tr("dialog.ok"), .answer = [closed = std::move(closed)](Answer) {
             if (closed) closed();
         }});
}

// A warning or an error reads the same: the message says what happened
void show_warning(std::string title, std::string message, std::function<void()> closed) {
    show_info(std::move(title), std::move(message), std::move(closed));
}
void show_error(std::string title, std::string message, std::function<void()> closed) {
    show_info(std::move(title), std::move(message), std::move(closed));
}

void frame(cui_ctx* ctx) {
    if (queue.empty()) return;
    Dialog& dialog = queue.front();
    std::string title = dialog.title;
    if (dialog.confirm) title = std::string(CUI_ICON_TRIANGLE_ALERT "  ") + title;
    title += "###dialog" + std::to_string(dialog.id);
    if (!std::exchange(dialog.shown, true)) ui::drop_focus(ctx);

    // CUI draws the title in the text colour
    cui_color& text = cui_theme_get(ctx)->colors[CUI_TOKEN_FOREGROUND];
    const cui_color body = text;
    text = dialog.confirm ? theme::colors(ctx).danger : theme::colors(ctx).heading;
    const cui_dialog_opts opts{.width = dialog_width(ctx, dialog), .no_close_button = true, .persistent = true};
    const bool drawn = cui_dialog_begin(ctx, title.c_str(), &dialog.open, &opts);
    text = body;
    if (!drawn) {  // it has faded out
        queue.pop_front();
        cui_request_redraw(ctx);
        return;
    }
    draw_message(ctx, dialog);
    std::optional<Answer> answer = draw_buttons(ctx, dialog);
    cui_dialog_end(ctx);
    if (!dialog.open) return;
    // Return on a button that has the keyboard presses that one
    if (!answer && cui_key_pressed(ctx, CUI_KEY_ESCAPE)) answer = dialog.closed;
    if (!answer && cui_key_pressed(ctx, CUI_KEY_ENTER)) answer = Answer(dialog.default_yes);
    if (!answer) return;
    dialog.open = false;
    cui_request_redraw(ctx);
    // After this frame, so the answer can change what is on screen
    ui_thread::post([callback = std::move(dialog.answer), value = *answer] {
        if (callback) callback(value);
    });
}

bool active() { return !queue.empty(); }
void clear() { queue.clear(); }

}  // namespace etvr::dialogs
