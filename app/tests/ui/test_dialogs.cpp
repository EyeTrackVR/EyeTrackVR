#include <optional>

#include "core/ui_thread.hpp"
#include "doctest.h"
#include "ui/dialogs.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;

namespace {

struct Screen {
    Shot shot;
    const Shot::Build build = [](cui_ctx* ctx) { dialogs::frame(ctx); };
    explicit Screen(const test::ShotOptions& options = {}) : shot(options) {
        dialogs::clear();
        ui_thread::drain();
    }
    void frames(int count) {
        for (int i = 0; i < count; i++) {
            ui_thread::drain();
            shot.frames(build);
        }
    }
    void key(cui_key key) {
        shot.key(key, build);
        frames(40);
    }
};

}  // namespace

TEST_CASE("Return and Escape answer") {
    Screen screen;
    std::optional<bool> answer;
    const auto keep = [&](bool yes) { answer = yes; };
    dialogs::ask_yes_no("Title", "Question?", keep);
    CHECK_FALSE(dialogs::active());  // shown by the UI thread
    screen.frames(30);
    CHECK(dialogs::active());
    screen.key(CUI_KEY_ENTER);
    CHECK(answer == true);
    CHECK_FALSE(dialogs::active());

    dialogs::ask_yes_no("Title", "Question?", keep);
    screen.frames(30);
    screen.key(CUI_KEY_ESCAPE);
    CHECK(answer == false);

    answer.reset();
    dialogs::ask_yes_no("Title", "Delete it?", keep, true);  // destructive: Return is No
    screen.frames(30);
    screen.key(CUI_KEY_ENTER);
    CHECK(answer == false);
}

TEST_CASE("closing a question for later is no answer") {
    Screen screen;
    int calls = 0;
    std::optional<bool> answer = true;
    const auto keep = [&](std::optional<bool> a) {
        answer = a;
        calls++;
    };
    dialogs::ask_yes_no_later("Title", "Question?", keep, "Do it", "Never");
    screen.frames(30);
    screen.shot.keep("dialog-later");
    screen.key(CUI_KEY_ESCAPE);
    CHECK(calls == 1);
    CHECK_FALSE(answer.has_value());
}

TEST_CASE("dialogs wait for each other") {
    Screen screen;
    std::string order;
    dialogs::show_message("One", "First", [&] { order += "1"; });
    dialogs::ask_yes_no("Two", "Second", [&](bool) { order += "2"; });
    screen.frames(30);
    CHECK(order.empty());
    screen.key(CUI_KEY_ENTER);
    CHECK(order == "1");
    CHECK(dialogs::active());
    screen.key(CUI_KEY_ENTER);
    CHECK(order == "12");
}

TEST_CASE("dialog pictures") {
    for (const bool light : {false, true}) {
        Screen screen({.width = 720, .height = 540, .light = light, .language = light ? "ru" : "en", .scale = 2});
        const std::string text = tr("settings_base.delete_config_message");
        const size_t line = text.find('\n');
        std::optional<bool> confirmed;
        dialogs::ask_confirm(text.substr(0, line), text.substr(line + 1), tr("settings_base.delete_config_title"),
                             [&](bool yes) { confirmed = yes; });
        dialogs::ask_yes_no(tr("camera.quest_switch_title"), tr("camera.quest_switch_track", {{"name", "Quest Pro"}}), {});
        std::string many;
        for (int i = 0; i < 400; i++) many += "word ";
        dialogs::show_message("EyeTrackVR", many);
        screen.frames(40);
        const std::string suffix = light ? "-light" : "-dark";
        screen.shot.keep("dialog-confirm" + suffix);
        screen.key(CUI_KEY_ENTER);
        CHECK(confirmed == false);
        screen.shot.keep("dialog-yes-no" + suffix);
        screen.key(CUI_KEY_ENTER);
        screen.shot.keep("dialog-long" + suffix);
        dialogs::clear();
    }
}
