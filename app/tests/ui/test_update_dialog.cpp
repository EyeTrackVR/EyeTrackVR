#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/clock.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "ui/dialogs.hpp"
#include "ui/shot.hpp"
#include "ui/update_dialog.hpp"

using namespace etvr;
using test::Shot;

namespace {

const auto folder = std::filesystem::temp_directory_path() / "etvr-ui-update";

updater::Update some_update(std::string notes = {}) {
    updater::Update update;
    update.version = "EyeTrackApp 0.3.0 BETA 9";
    update.prerelease = true;
    update.notes = std::move(notes);
    return update;
}

struct Screen {
    ConfigStore config{folder};
    Shot shot;
    std::vector<std::string> log;  // UI thread
    std::string skipped;           // what the last check was given
    std::atomic<int> checks{0}, downloads{0};
    std::function<std::optional<updater::Update>()> answer = [] { return some_update(); };
    std::function<void(const Event&, const std::function<void(int64_t, int64_t)>&)> download;
    std::atomic<bool> steamvr{false};
    std::function<void()> launch;
    bool installable = true;
    std::unique_ptr<UpdateDialog> dialog;

    explicit Screen(const test::ShotOptions& options = {}) : shot(options) {
        std::filesystem::create_directories(folder);
        std::ofstream(folder / "installer.exe") << "verified";
        dialogs::clear();
        ui_thread::drain();
        dialog = std::make_unique<UpdateDialog>(
            config, UpdateDialog::Actions{[this] { log.push_back("quit"); }, [this] { log.push_back("front"); }}, "EyeTrackApp 0.3.0 BETA 8",
            UpdateDialog::Engine{
                [this](const std::string&, bool, const std::string& skip) {
                    checks++;
                    skipped = skip;
                    return answer();
                },
                [this](const updater::Update&, const std::function<void(int64_t, int64_t)>& progress, const Event& cancel) {
                    downloads++;
                    if (download) download(cancel, progress);
                    return folder / "installer.exe";
                },
                [this] { return steamvr.load(); },
                [this](const paths::fs::path&) {
                    if (launch) launch();
                },
                [this](const updater::Update&) { return installable; },
                [this](const std::string& url) { log.push_back("open " + url); },
            });
    }
    ~Screen() { dialogs::clear(); }

    void build(cui_ctx* ctx) {
        dialog->frame(ctx);
        dialogs::frame(ctx);
    }
    void frames(int count = 1) {
        for (int i = 0; i < count; i++) {
            ui_thread::drain();
            shot.frames([this](cui_ctx* ctx) { build(ctx); });
        }
    }
    bool until(const std::function<bool()>& done) {
        const double end = now_s() + 5;
        while (!done()) {
            if (now_s() > end) return false;
            frames();
            sleep_s(0.001);
        }
        frames(30);  // animations
        return true;
    }
    void open() {
        dialog->check_now();
        REQUIRE(until([&] { return dialog->shown(); }));
    }
    // The nth button that can be pressed. In order: skip, later or cancel, download page, install
    void press(int n) {
        const Shot::Build draw = [this](cui_ctx* ctx) { build(ctx); };
        shot.click({1, 1, 2, 2}, draw);
        for (int i = 0; i < n; i++) shot.key(CUI_KEY_TAB, draw);
        shot.key(CUI_KEY_ENTER, draw);
    }
};

constexpr int kSkip = 1, kLater = 2, kPage = 3, kInstall = 4;
constexpr int kCancel = 1, kLaterWhileInstalling = 1;  // skip and install are off then

}  // namespace

TEST_CASE("what an update check shows") {
    SUBCASE("at startup, nothing new or no network: nothing") {
        Screen screen;
        SUBCASE("up to date") { screen.answer = [] { return std::nullopt; }; }
        SUBCASE("offline") {
            screen.answer = []() -> std::optional<updater::Update> { throw std::runtime_error("offline"); };
        }
        screen.config.edit([](Config& c) { c.settings.gui_update_skip_version = "0.3.0 BETA 9"; });
        screen.dialog->check_at_startup();
        REQUIRE(screen.until([&] { return screen.checks == 1; }));
        CHECK_FALSE(screen.dialog->shown());
        CHECK_FALSE(dialogs::active());
        CHECK(screen.skipped == "0.3.0 BETA 9");
    }
    SUBCASE("when the user asked: a message") {
        Screen screen;
        SUBCASE("up to date") { screen.answer = [] { return std::nullopt; }; }
        SUBCASE("offline") {
            screen.answer = []() -> std::optional<updater::Update> { throw std::runtime_error("offline"); };
        }
        update_dialog::check_now();
        update_dialog::check_now();  // before the first answer
        CHECK(screen.until([] { return dialogs::active(); }));
        CHECK(screen.checks == 1);
        CHECK_FALSE(screen.dialog->shown());
    }
    SUBCASE("a new version: one window") {
        Screen screen;
        screen.config.edit([](Config& c) { c.settings.gui_update_skip_version = "0.3.0 BETA 9"; });
        screen.open();
        CHECK(screen.skipped.empty());  // asking shows a skipped version again
        screen.dialog->check_now();
        screen.frames(3);
        CHECK(screen.checks == 1);
    }
    SUBCASE("turned off") {
        Screen screen;
        screen.config.edit([](Config& c) { c.settings.gui_update_check = false; });
        screen.dialog->check_at_startup();
        sleep_s(0.02);
        screen.frames(3);
        CHECK(screen.checks == 0);
    }
}

TEST_CASE("the update window waits for an open dialog") {
    Screen screen;
    dialogs::ask_yes_no("Title", "Question?", {});
    screen.frames(3);
    screen.dialog->check_at_startup();
    REQUIRE(screen.until([&] { return screen.checks == 1; }));
    CHECK_FALSE(screen.dialog->shown());
    dialogs::clear();
    CHECK(screen.until([&] { return screen.dialog->shown(); }));
}

TEST_CASE("the field behind the update window stops hearing the keyboard") {
    Screen screen;
    std::string typed;
    const auto frames = [&] {
        for (int i = 0; i < 10; i++) {
            ui_thread::drain();
            screen.shot.frames([&](cui_ctx* ctx) {
                ui::entry(ctx, "field", typed, {.focus = true});
                screen.build(ctx);
            });
        }
    };
    frames();
    screen.shot.type("a");
    frames();
    CHECK(typed == "a");
    screen.dialog->check_now();
    for (const double end = now_s() + 5; !screen.dialog->shown() && now_s() < end; sleep_s(0.001)) frames();
    REQUIRE(screen.dialog->shown());
    frames();
    screen.shot.type("b");
    frames();
    CHECK(typed == "a");
}

TEST_CASE("Skip remembers the version, Later does not") {
    Screen screen;
    screen.open();
    screen.press(kLater);
    CHECK_FALSE(screen.dialog->shown());
    CHECK(screen.config.get()->settings.gui_update_skip_version.empty());
    screen.open();
    screen.press(kPage);
    CHECK(screen.log == std::vector<std::string>{std::string("open ") + updater::kReleasesPage});
    CHECK(screen.dialog->shown());
    screen.press(kSkip);
    CHECK_FALSE(screen.dialog->shown());
    CHECK(screen.config.get()->settings.gui_update_skip_version == "EyeTrackApp 0.3.0 BETA 9");
}

TEST_CASE("an update waits for SteamVR and retries without downloading again") {
    Screen screen;
    int launches = 0;
    screen.launch = [&] { launches++; };
    screen.steamvr = true;
    screen.open();
    screen.press(kInstall);
    REQUIRE(screen.until([] { return dialogs::active(); }));  // said in a popup as well
    CHECK(screen.log == std::vector<std::string>{"front"});
    dialogs::clear();
    screen.steamvr = false;
    screen.press(kInstall);
    REQUIRE(screen.until([&] { return screen.log.back() == "quit"; }));
    CHECK(launches == 1);
    CHECK(screen.downloads == 1);
    CHECK_FALSE(screen.dialog->shown());
}

TEST_CASE("a download shows its progress and can be cancelled") {
    Screen screen;
    Event started, stopped;
    screen.download = [&](const Event& cancel, const std::function<void(int64_t, int64_t)>& progress) {
        progress(37, 100);
        started.set();
        while (!cancel.is_set()) sleep_s(0.001);
        stopped.set();
        throw updater::Cancelled("cancelled");
    };
    screen.open();
    screen.press(kInstall);
    REQUIRE(started.wait_for(5));
    screen.frames(30);
    screen.shot.keep("update-downloading");
    CHECK(screen.dialog->shown());
    screen.press(kCancel);
    CHECK_FALSE(screen.dialog->shown());
    CHECK(stopped.wait_for(5));
    screen.frames(30);
    CHECK(screen.log.empty());
}

TEST_CASE("a failed download can be tried again") {
    Screen screen;
    screen.download = [&](const Event&, const std::function<void(int64_t, int64_t)>&) {
        if (screen.downloads == 1) throw updater::UpdateError("checksum");
    };
    screen.open();
    screen.press(kInstall);
    REQUIRE(screen.until([&] { return screen.downloads == 1; }));
    sleep_s(0.02);
    screen.frames(30);
    screen.press(kInstall);
    CHECK(screen.until([&] { return !screen.log.empty() && screen.log.back() == "quit"; }));
    CHECK(screen.downloads == 2);
}

TEST_CASE("Windows' permission prompt does not block, and No keeps the download") {
    Screen screen;
    Event asked, answered;
    screen.launch = [&] {
        asked.set();
        answered.wait_for(10);
        throw std::runtime_error("The operation was canceled by the user");
    };
    screen.open();
    screen.press(kInstall);
    REQUIRE(screen.until([&] { return asked.is_set(); }));
    CHECK(screen.log == std::vector<std::string>{"front"});  // the prompt opens in front only for the app in front
    screen.shot.keep("update-permission");
    screen.press(kLaterWhileInstalling);  // only hides it
    CHECK_FALSE(screen.dialog->shown());
    answered.set();
    sleep_s(0.02);
    screen.frames(30);
    CHECK(screen.log.size() == 1);

    screen.dialog->check_now();  // the same window, with its download
    screen.frames(30);
    CHECK(screen.dialog->shown());
    CHECK(screen.checks == 1);
    screen.launch = {};
    screen.press(kInstall);
    CHECK(screen.until([&] { return screen.log.back() == "quit"; }));
    CHECK(screen.downloads == 1);
}

TEST_CASE("the window can go while Windows still asks") {
    const auto asked = std::make_shared<Event>(), answered = std::make_shared<Event>(), left = std::make_shared<Event>();
    {
        Screen screen;
        screen.launch = [=] {
            asked->set();
            answered->wait_for(10);
            left->set();
        };
        // The job outlives this screen: its engine is on its own then
        screen.open();
        screen.press(kInstall);
        REQUIRE(screen.until([&] { return asked->is_set(); }));
        const double before = now_s();
        screen.dialog.reset();
        CHECK(now_s() - before < 1);
        answered->set();
        CHECK(left->wait_for(5));
    }
}

TEST_CASE("update window pictures") {
    const std::string notes =
        "## What's changed\n\n- New **NEXT** models for the Bigscreen Beyond and PSVR2 #412\n- Fixed the gaze scale after a calibration\n"
        "- Quest: the camera stream reconnects by itself\n\n### Fixes\n\n- Linux: the contribution check opens again\n"
        "- Less memory with two cameras\n- `eyetrack_settings.json` is written only when it changed\n\n"
        "**Full changelog**: https://github.com/EyeTrackVR/EyeTrackVR/compare/a...b\n\n> [!NOTE]\n> SteamVR has to be closed.\n\n"
        "1. Download\n2. Install\n3. Calibrate again\n";
    struct Look {
        const char* language;
        bool light;
        int width, height;
        bool installable, notes;
    };
    for (const Look look : {Look{"en", false, 900, 760, true, true}, Look{"de", true, 720, 540, true, true}, Look{"ru", false, 720, 540, true, true},
                            Look{"ja", true, 1400, 900, false, true}, Look{"en", true, 720, 540, false, false}}) {
        Screen screen({.width = look.width, .height = look.height, .light = look.light, .language = look.language, .scale = 2});
        screen.installable = look.installable;
        screen.answer = [&] { return some_update(look.notes ? notes : ""); };
        screen.open();
        screen.shot.keep(std::string("update-") + look.language + (look.light ? "-light-" : "-dark-") + std::to_string(look.width));
    }
}
