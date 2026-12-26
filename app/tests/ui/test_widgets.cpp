#include <memory>
#include <opencv2/imgproc.hpp>
#include <stdexcept>

#include "doctest.h"
#include "ui/shell.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;

namespace {

int count_color(const cv::Mat& rgba, cui_color color) {
    cv::Mat mask;
    cv::inRange(rgba, cv::Scalar(color.r, color.g, color.b, 255), cv::Scalar(color.r, color.g, color.b, 255), mask);
    return cv::countNonZero(mask);
}

struct StubPage final : Page {
    std::vector<std::string>& log;
    std::string name;
    PageStyle look;
    bool broken = false;
    StubPage(std::vector<std::string>& events, std::string n, PageStyle style) : log(events), name(std::move(n)), look(style) {}
    const std::string& title() const override { return name; }
    PageStyle style() const override { return look; }
    void on_show() override { log.push_back("show " + name); }
    void on_hide() override { log.push_back("hide " + name); }
    void frame(cui_ctx* ctx) override {
        const auto column = ui::column(ctx);
        ui::text(ctx, name);
        if (broken) throw std::runtime_error("broken page");
    }
};

}  // namespace

TEST_CASE("buttons click, and only when enabled") {
    Shot shot;
    int clicks = 0;
    bool on = true, busy = false;
    cui_rect at{}, turn{};
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto row = ui::row(ctx, {.gap = 8});
        if (ui::button(ctx, "Press", {.enabled = on, .busy = busy})) clicks++;
        at = cui_last_rect(ctx);
        const auto scope = ui::enabled(ctx, on);
        if (ui::icon_button(ctx, "turn", icons::Drawn::TurnLeft)) clicks += 100;
        turn = cui_last_rect(ctx);
    };
    shot.frames(build, 2);
    shot.click(at, build);
    CHECK(clicks == 1);
    shot.click(turn, build);
    CHECK(clicks == 101);
    on = false;
    shot.click(at, build);
    shot.click(turn, build);
    on = busy = true;
    shot.click(at, build);
    CHECK(clicks == 101);
}

TEST_CASE("tab skips busy and disabled controls and shows focus on a selected flip") {
    Shot shot({.width = 260, .height = 80, .light = true});
    bool clicked = false;
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto row = ui::row(ctx, {.pad = 12, .gap = 8});
        ui::button(ctx, "Scan", {.busy = true});
        ui::icon_button(ctx, "turn", icons::Drawn::TurnLeft, {.enabled = false});
        if (ui::icon_button(ctx, "flip", icons::Drawn::FlipVertical, {.look = ui::Look::Accent})) clicked = true;
    };
    shot.frames(build, 2);
    const auto white = [&] { return count_color(shot.pixels(), theme::palette(true).on_accent); };
    const int before = white();
    shot.key(CUI_KEY_TAB, build);
    CHECK(cui_focus_visible(shot.ctx(), cui_make_id(shot.ctx(), "flip")));
    CHECK(white() > before + 40);
    shot.key(CUI_KEY_SPACE, build);
    CHECK(clicked);
}

TEST_CASE("an entry edits a string and says when it is left") {
    Shot shot;
    std::string value = "12";
    ui::Edit last, seen;
    cui_rect at{}, other{};
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.pad = 20, .gap = 20});
        last = ui::entry(ctx, "field", value, {.max_length = 4});
        at = cui_last_rect(ctx);
        std::string second = "x";
        ui::entry(ctx, "second", second);
        other = cui_last_rect(ctx);
        seen.changed |= last.changed;
        seen.submitted |= last.submitted;
        seen.left |= last.left;
    };
    shot.frames(build, 2);
    shot.click(at, build);
    shot.key(CUI_KEY_END, build);
    shot.type("345678");
    shot.frames(build, 2);
    CHECK(value.size() == 4);
    CHECK(value.substr(0, 3) == "123");
    CHECK(seen.changed);
    CHECK_FALSE(seen.submitted);
    shot.key(CUI_KEY_ENTER, build);
    CHECK(seen.submitted);
    seen = {};
    shot.click(other, build);
    CHECK(seen.left);
    CHECK_FALSE(seen.changed);
}

TEST_CASE("a combo box takes typed text and a pick from its list") {
    Shot shot({.width = 400, .height = 300});
    std::string value = "COM1";
    const std::vector<std::string> items{"COM3", "COM4", "http://192.168.0.12"};
    int picked = 0;
    cui_rect box{};
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.width = CUI_FILL, .pad = 20});
        const cui_box named{.id = "around"};
        const cui_id id = cui_box_begin(ctx, &named);
        if (ui::combo(ctx, "camera", value, items, {.width = CUI_PX(200)}).submitted) picked++;
        cui_box_end(ctx);
        box = cui_get_rect(ctx, id);
    };
    shot.frames(build, 2);
    const auto pick = [&](float row) {
        shot.click({box.x + 200 - 28, box.y, 26, box.h}, build);
        shot.frames(build, 30);
        shot.keep("combo");
        shot.click({box.x + 20, box.y + box.h + 6 + 5 + 33 * row, 60, 32}, build);
        shot.frames(build, 30);
    };
    pick(1);
    CHECK(value == "COM4");
    CHECK(picked == 1);
    pick(2);
    CHECK(value == items[2]);
    shot.click({box.x + 100, box.y, 20, box.h}, build);
    shot.key(CUI_KEY_END, build);
    shot.type("/x");
    shot.frames(build, 2);
    CHECK(value == items[2] + "/x");
}

TEST_CASE("a tooltip waits, and explains disabled controls") {
    Shot shot({.width = 500, .height = 200, .language = "ru"});
    const std::string tip = tr("settings_general.vr_dashboard_tip") + " " + tr("settings_general.vr_dashboard_tip") + " " +
                            tr("settings_general.vr_dashboard_tip");
    cui_rect at{};
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.pad = 20});
        ui::button(ctx, "Off", {.enabled = false, .tooltip = tip});
        at = cui_last_rect(ctx);
    };
    const auto drawn = [&] { return count_color(shot.pixels(), theme::palette(false).tooltip_bg) > 2000; };
    shot.frames(build, 2);
    shot.move_to(at);
    shot.frames(build, 15);
    CHECK_FALSE(drawn());
    shot.frames(build, 45);
    CHECK(drawn());
    shot.keep("tooltip");
    shot.move(480, 5);
    shot.frames(build, 30);
    CHECK_FALSE(drawn());
}

TEST_CASE("an image shows its latest version") {
    Shot shot({.width = 100, .height = 100});
    cv::Mat picture(40, 40, CV_8UC3, cv::Scalar(0, 0, 255));
    uint64_t version = 1;
    const Shot::Build build = [&](cui_ctx* ctx) { ui::image(ctx, "eye", picture, version); };
    const auto red = [&] { return count_color(shot.pixels(), {255, 0, 0, 255}); };
    const auto green = [&] { return count_color(shot.pixels(), {0, 255, 0, 255}); };
    shot.frames(build, 2);
    CHECK(red() == 1600);
    picture = cv::Mat(40, 40, CV_8UC3, cv::Scalar(0, 255, 0));
    version++;
    shot.frames(build, 2);
    CHECK(green() == 1600);
    picture = cv::Mat(20, 20, CV_8U, cv::Scalar(255));  // another size and format
    version++;
    shot.frames(build, 2);
    CHECK(count_color(shot.pixels(), {255, 255, 255, 255}) == 400);
    shot.frames([](cui_ctx*) {}, 400);  // its texture goes, and comes back when it is drawn again
    shot.frames(build, 2);
    CHECK(count_color(shot.pixels(), {255, 255, 255, 255}) == 400);
}

TEST_CASE("the shell shows pages and survives a broken one") {
    ConfigStore config(std::filesystem::temp_directory_path() / "etvr-ui-shell");
    std::vector<std::string> events;  // outlives the shell, which hides its page at the end
    Shell shell(config);
    Shot shot;
    const auto frames = [&](int count) { shot.raw_frames([&](cui_ctx* ctx) { shell.frame(ctx); }, count); };
    auto first = std::make_unique<StubPage>(events, "one", PageStyle{.icon = icons::kHome});
    StubPage& one = *first;
    shell.add_page("one", std::move(first));
    shell.add_page("two", std::make_unique<StubPage>(events, "two", PageStyle{.icon = icons::kSettings}));
    shell.add_page("full", std::make_unique<StubPage>(events, "full", PageStyle{.navigation = false, .bottom_row = false}));
    const auto accent = [&] { return count_color(shot.pixels(), theme::palette(false).accent); };

    frames(20);
    CHECK(shell.current() == "one");
    CHECK(accent() > 500);  // the current page's button
    shell.show("full");
    shell.show("unknown");
    frames(20);
    CHECK(shell.current() == "full");
    CHECK(accent() == 0);  // no navigation
    shell.back();
    frames(20);
    CHECK(events == std::vector<std::string>{"show one", "hide one", "show full", "hide full", "show one"});

    one.broken = true;
    frames(3);
    CHECK(accent() > 500);
    // The second navigation button still works
    const auto click = [&](float x, float y) {
        shot.move(x, y);
        frames(1);
        shot.press();
        frames(1);
        shot.release();
        frames(2);
    };
    click(130, 26);
    CHECK(shell.current() == "two");
}

TEST_CASE("Japanese text wraps beside a button") {
    Shot shot({.width = 300, .height = 300});
    cui_rect button{}, below{};
    const Shot::Build build = [&](cui_ctx* ctx) {
        const auto column = ui::column(ctx, {.width = CUI_FILL});
        {
            const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10});
            ui::text(ctx, "レポートとログはこのコンピューター上で暗号化され、開発者だけが読むことができます。", {.width = CUI_FILL});
            ui::button(ctx, "OK");
            button = cui_last_rect(ctx);
        }
        ui::button(ctx, "Below");
        below = cui_last_rect(ctx);
    };
    shot.frames(build, 3);
    CHECK(button.x + button.w <= 300);
    CHECK(below.y > 50);  // the text took several lines
}
