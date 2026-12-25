#include <atomic>
#include <chrono>
#include <filesystem>
#include <opencv2/core.hpp>
#include <random>
#include <thread>

#include "core/ui_thread.hpp"
#include "doctest.h"
#include "ui/dialogs.hpp"
#include "ui/shot.hpp"
#include "ui/wizard_page.hpp"
#include "vr/dfr.hpp"

using namespace etvr;
using test::Shot;

namespace {

constexpr cui_id kCheckbox = 0xC0EC0001u;  // CUI mixes it into a checkbox's id
constexpr const char* kLeft = "http://ETVR-Left.local/";
constexpr const char* kRight = "http://ETVR-Right.local/";

struct FakeNavigator final : Navigator {
    std::string page = "wizard";
    void show(std::string_view id) override { page = id; }
    void back() override {}
    const std::string& current() const override { return page; }
    void quit() override {}
};

struct NoCapture final : cv::VideoCapture {
    bool open(const cv::String&, int) override { return false; }
    bool open(const cv::String&, int, const std::vector<int>&) override { return false; }
    bool open(int, int) override { return false; }
    bool open(int, int, const std::vector<int>&) override { return false; }
    bool isOpened() const override { return false; }
};

// The page over the real engine, with searches that find what the test says and cameras that never open
struct Wizard {
    std::filesystem::path folder = std::filesystem::temp_directory_path() / ("etvr-wizard-" + std::to_string(std::random_device{}()));
    ConfigStore config{folder};
    OscQueue queue{16};
    FakeNavigator navigator;
    std::vector<std::string> network;
    std::vector<std::pair<std::string, std::string>> serial;
    std::vector<UvcCamera> webcams;
    Event go_on;  // the webcam search and an install wait for it
    std::atomic<int> scans{0};
    FoveationFacts facts{.has_routes = true, .steamvr = true, .runtime = "SteamVR", .runtime_steamvr = true, .pimax_applies = true};
    std::optional<dfr_setup::Failure> failure;
    std::atomic<int> installs{0}, installing{0};
    bool foveation = false, psvr2 = false;
    std::unique_ptr<TrackingController> tracking;
    std::unique_ptr<DfrController> dfr;
    std::unique_ptr<WizardPage> page;
    Shot shot;
    const Shot::Build draw = [this](cui_ctx* ctx) {
        ui_thread::drain();
        page->frame(ctx);
    };

    explicit Wizard(const test::ShotOptions& look = {}) : shot(look) {
        std::filesystem::create_directories(folder);
        go_on.set();
    }
    ~Wizard() {
        go_on.set();
        page.reset();
        while (installing) std::this_thread::yield();  // the page doesn't wait for it, and it uses what is below
        dfr.reset();
        tracking.reset();
        ui_thread::drain();
        dialogs::clear();
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        i18n::init("en");
    }

    void open() {
        TrackingControllerDeps deps;
        deps.searches.network = [this] {
            scans++;
            return network;
        };
        deps.searches.serial = [this](const std::vector<CaptureSource>&) { return serial; };
        deps.searches.uvc = [this] {
            go_on.wait_for(10);
            return webcams;
        };
        deps.steam_frame = false;
        deps.psvr2_supported = psvr2;
        deps.eye.camera.new_capture = [] { return std::make_unique<NoCapture>(); };
        deps.eye.camera.open_mjpeg = [](const std::string&) { return OpenedMjpeg{}; };
        deps.eye.camera.open_port = [](const std::string&, const serial::PortOptions&) { return std::unique_ptr<serial::Port>{}; };
        tracking = std::make_unique<TrackingController>(config, queue, std::move(deps));
        dfr = std::make_unique<DfrController>(config);
        WizardDeps wizard;
        wizard.psvr2_supported = psvr2;
        wizard.foveation.supported = [this] { return foveation; };
        wizard.foveation.installable = true;
        wizard.foveation.look = [this](const paths::fs::path&) { return facts; };
        wizard.foveation.install = [this](const paths::fs::path&, const std::function<void(dfr_setup::Step)>& progress) {
            struct Running {
                std::atomic<int>& count;
                ~Running() { count--; }
            } running{installing};
            installing++;
            installs++;
            progress(dfr_setup::Step::Download);
            go_on.wait_for(10);
            if (failure) throw dfr_setup::SetupError(*failure);
            facts.pimax_installed = facts.quad_views_installed = true;
            return paths::fs::path{};
        };
        page = std::make_unique<WizardPage>(AppContext{config, navigator}, *tracking, *dfr, std::move(wizard));
        page->on_show();
        shot.frames(draw, 3);
    }

    // Draws until done() holds; background results arrive meanwhile
    template <class Done>
    bool wait(Done done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!done()) {
            if (std::chrono::steady_clock::now() > end) return false;
            shot.frames(draw);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        shot.frames(draw, 2);
        return true;
    }

    cui_rect at(const char* id, std::initializer_list<int> scopes = {}, const char* widget = nullptr, cui_id kind = 0) {
        cui_ctx* ctx = shot.ctx();
        for (const int scope : scopes) cui_push_id_int(ctx, scope);
        if (widget) cui_push_id(ctx, widget);
        const cui_rect rect = cui_get_rect(ctx, cui_make_id(ctx, id) ^ kind);
        if (widget) cui_pop_id(ctx);
        for (size_t i = 0; i < scopes.size(); i++) cui_pop_id(ctx);
        return rect;
    }
    void click(cui_rect rect) {
        REQUIRE(rect.w > 0);
        shot.click(rect, draw);
        shot.move(1, 1);
        shot.frames(draw, 4);
    }
    void tick(const char* id) { click(at(id, {4}, nullptr, kCheckbox)); }
    void next() { click(at("###next")); }
    void back() { click(at("###back")); }
    void pick_headset(int index) { click(at("card", {1, index})); }
    WizardStep step() const { return page->step().value(); }
    Settings settings() const { return config.get()->settings; }
    std::string source(EyeId eye) const { return source_text(config.get()->eye(eye).capture_source); }
    Camera& camera(EyeId eye) { return tracking->eye(eye).camera(); }
    void to_cameras() {
        next();
        next();
        REQUIRE(step() == WizardStep::Cameras);
    }
};

}  // namespace

TEST_CASE("wizard: a walk through setup with two named cameras") {
    Wizard w;
    w.network = {kRight, kLeft};
    w.open();
    CHECK(w.step() == WizardStep::Language);
    CHECK(!w.page->style().navigation);
    w.back();  // off on the first step
    CHECK(w.step() == WizardStep::Language);

    w.next();
    w.shot.keep("wizard-headset");
    w.next();
    REQUIRE(w.step() == WizardStep::Cameras);
    w.shot.keep("wizard-cameras");
    CHECK(w.wait([&] {  // Next works once the scan has filled in the cameras
        w.next();
        return w.step() == WizardStep::Rotate;
    }));
    CHECK(w.source(EyeId::Left) == kLeft);
    CHECK(w.source(EyeId::Right) == kRight);
    CHECK(w.page->style().refresh_hz > 0);
    w.shot.keep("wizard-rotate");

    w.next();
    CHECK(w.step() == WizardStep::Done);  // no foveated rendering step here
    w.shot.keep("wizard-done");
    CHECK(w.page->style().refresh_hz == 0);
    CHECK(!w.settings().gui_setup_wizard_done);
    w.next();
    CHECK(w.settings().gui_setup_wizard_done);
    CHECK(w.navigator.page == "tracking");
    CHECK(!w.page->paused());
    w.page->on_hide();
    CHECK(!w.page->paused());
    w.page->on_show();  // starts over
    CHECK(w.step() == WizardStep::Language);
}

TEST_CASE("wizard: a guessed pair can be swapped, and the choice outlives a rescan") {
    Wizard w;
    w.serial = {{"USB (COM3)", "COM3"}, {"USB (COM4)", "COM4"}};
    w.open();
    w.to_cameras();
    REQUIRE(w.wait([&] {
        w.next();
        return w.step() == WizardStep::Rotate;
    }));
    CHECK(w.source(EyeId::Left) == "COM3");
    CHECK(w.source(EyeId::Right) == "COM4");
    w.back();
    w.click(w.at("###swap", {2}));
    w.next();
    CHECK(w.source(EyeId::Left) == "COM4");
    CHECK(w.source(EyeId::Right) == "COM3");
    w.back();
    w.network = {kLeft, kRight};
    w.click(w.at("###rescan", {2}));
    REQUIRE(w.wait([&] { return w.scans == 2; }));
    w.next();
    CHECK(w.source(EyeId::Left) == "COM4");
    CHECK(w.source(EyeId::Right) == "COM3");
}

TEST_CASE("wizard: without a camera there is no way on but skipping or typing an address") {
    Wizard w;
    w.go_on.clear();
    w.open();
    w.to_cameras();
    const float searching = w.at("box", {2}, "right").y;
    w.go_on.set();
    REQUIRE(w.wait([&] { return w.at("box", {2}, "right").y > searching; }));  // help appeared above the fields
    w.next();
    CHECK(w.step() == WizardStep::Cameras);

    w.click(w.at("box", {2}, "right"));
    w.shot.type("192.168.1.20");
    w.shot.frames(w.draw, 2);
    w.next();
    CHECK(w.step() == WizardStep::Rotate);
    CHECK(w.source(EyeId::Left).empty());
    CHECK(w.source(EyeId::Right) == "http://192.168.1.20/");
    CHECK(w.at("cw", {3, static_cast<int>(EyeId::Left)}).w == 0);  // nothing to turn there
    CHECK(w.at("cw", {3, static_cast<int>(EyeId::Right)}).w > 0);

    w.click(w.at("###skip"));
    CHECK(w.settings().gui_setup_wizard_done);
    CHECK(w.navigator.page == "tracking");
}

TEST_CASE("wizard: a Bigscreen Beyond has one camera for both eyes and nothing to turn") {
    Wizard w;
    w.webcams = {{0, "Integrated Webcam", "a"}, {1, "Bigscreen Bigeye", "b"}};
    w.config.edit([](Config& c) { c.left_eye.rotation_angle = 90; });
    w.open();
    w.next();
    w.pick_headset(1);
    w.next();
    CHECK(w.settings().gui_setup_mode == "bigscreen");
    CHECK(w.at("box", {2}, "right").w == 0);
    CHECK(w.wait([&] {
        w.next();
        return w.step() == WizardStep::Done;
    }));
    CHECK(w.source(EyeId::Left) == "uvc:Bigscreen Bigeye@b");
    CHECK(w.source(EyeId::Right) == w.source(EyeId::Left));
    CHECK(w.config.get()->left_eye.rotation_angle == 0);
    w.back();
    CHECK(w.step() == WizardStep::Cameras);
}

TEST_CASE("wizard: one camera for both eyes may be the one the right eye had") {
    Wizard w;
    w.go_on.clear();  // the end of the scan would move the fields
    w.config.edit([](Config& c) {
        c.left_eye.capture_source = std::string("COM3");
        c.right_eye.capture_source = std::string("uvc:Headset Camera@b");  // not found by the scan: listed by its name
    });
    w.open();
    w.next();
    w.pick_headset(1);
    w.next();
    const cui_rect field = w.at("box", {2}, "left");
    REQUIRE(field.w > 0);
    w.click({field.x + field.w - 24, field.y, 20, field.h});
    w.shot.frames(w.draw, 30);
    w.click({field.x + 20, field.y + field.h + 48, 40, 10});  // its second entry
    w.next();
    CHECK(w.source(EyeId::Left) == "uvc:Headset Camera@b");
}

TEST_CASE("wizard: a PSVR2 is filled in while the scan still runs, over the old address") {
    Wizard w;
    w.psvr2 = true;
    w.config.edit([](Config& c) { c.left_eye.capture_source = c.right_eye.capture_source = std::string(kLeft); });
    w.open();
    w.go_on.clear();
    w.next();
    w.pick_headset(2);
    w.next();
    CHECK(w.wait([&] {
        w.next();
        return w.step() == WizardStep::Done;
    }));
    CHECK(w.source(EyeId::Left) == psvr2::kSource);
    CHECK(w.settings().gui_model_variant == "PSVR");
}

TEST_CASE("wizard: turning and mirroring a camera") {
    Wizard w;
    w.config.edit([](Config& c) {
        c.left_eye.capture_source = std::string("COM3");
        c.right_eye.capture_source = std::string("COM4");
        c.right_eye.rotation_angle = 45;  // set on the Tracking page
    });
    w.open();
    w.to_cameras();
    w.next();
    REQUIRE(w.step() == WizardStep::Rotate);
    const int left = static_cast<int>(EyeId::Left), right = static_cast<int>(EyeId::Right);
    // The angle counts counter-clockwise
    w.click(w.at("cw", {3, left}));
    CHECK(w.config.get()->left_eye.rotation_angle == 270);
    w.click(w.at("ccw", {3, left}));
    CHECK(w.config.get()->left_eye.rotation_angle == 0);
    w.click(w.at("ccw", {3, right}));
    CHECK(w.config.get()->right_eye.rotation_angle == 90);
    // A mirrored picture still turns the way its arrow points
    w.click(w.at("mirror", {3, left}));
    CHECK(w.config.get()->left_eye.next_flip_h);
    CHECK(!w.config.get()->right_eye.next_flip_h);
    w.click(w.at("cw", {3, left}));
    CHECK(w.config.get()->left_eye.rotation_angle == 90);
    w.click(w.at("mirror", {3, left}));
    CHECK(!w.config.get()->left_eye.next_flip_h);
}

TEST_CASE("wizard: live pictures are only taken while the rotation step shows") {
    Wizard w;
    w.config.edit([](Config& c) { c.left_eye.capture_source = std::string("COM3"); });
    w.open();
    w.to_cameras();
    CHECK(w.camera(EyeId::Left).extra_outputs().empty());
    w.next();
    REQUIRE(w.camera(EyeId::Left).extra_outputs().size() == 1);
    const cui_rect empty = w.at("picture", {3, static_cast<int>(EyeId::Left)});
    CHECK(empty.w == 0);

    // Another page pauses setup and lets go of the camera
    w.page->on_hide();
    CHECK(w.page->paused());
    CHECK(w.camera(EyeId::Left).extra_outputs().empty());
    CHECK(w.page->style().refresh_hz == 0);
    w.page->on_show();
    CHECK(!w.page->paused());
    CHECK(w.step() == WizardStep::Rotate);
    w.shot.frames(w.draw, 2);
    CHECK(w.camera(EyeId::Left).extra_outputs().size() == 1);
}

TEST_CASE("wizard: the preview is what NEXT gets") {
    // A wide picture with a white mark in its top left corner
    cv::Mat picture = cv::Mat::zeros(40, 80, CV_8UC3);
    picture(cv::Rect(0, 0, 8, 8)).setTo(cv::Scalar::all(255));
    const auto shown = [&](double degrees, const std::optional<NextView>& view = std::nullopt) {
        return wizard_preview(picture, "etvr", EyeId::Left, degrees, 160, view);
    };
    const auto white = [](const cv::Mat& m, int x, int y) { return m.at<cv::Vec3b>(y < 0 ? m.rows + y : y, x < 0 ? m.cols + x : x)[0] > 200; };
    CHECK(shown(0).size() == cv::Size(160, 80));
    CHECK(white(shown(0), 4, 4));
    CHECK(shown(90).size() == cv::Size(80, 160));
    CHECK(white(shown(90), 4, -5));  // counter-clockwise
    CHECK(white(shown(270), -5, 4));
    CHECK(white(shown(0, NextView{.flip_h = true}), -5, 4));
    // One picture with both eyes: each gets its half
    CHECK(wizard_preview(picture, "bigscreen", EyeId::Left, 0, 20, {}).size() == cv::Size(20, 20));
    CHECK(white(wizard_preview(picture, "bigscreen", EyeId::Left, 0, 40, {}), 2, 2));
    CHECK(!white(wizard_preview(picture, "bigscreen", EyeId::Right, 0, 40, {}), 2, 2));
}

TEST_CASE("wizard: the turn buttons stay in view in a small window") {
    for (const char* language : {"en", "de", "ru"}) {
        Wizard w({.width = 720, .height = 490, .language = language});  // the shell's bottom row takes the rest of 540
        w.config.edit([](Config& c) { c.left_eye.capture_source = std::string("COM3"); });
        w.open();
        w.to_cameras();
        w.next();
        w.shot.frames(w.draw, 10);
        const cui_rect button = w.at("cw", {3, static_cast<int>(EyeId::Left)}), area = w.at("step", {3});
        CAPTURE(language);
        CHECK(button.y + button.h <= area.y + area.h);
    }
}

TEST_CASE("wizard: picking a language shows it at once and keeps the choices") {
    Wizard w;
    w.open();
    w.next();
    w.pick_headset(1);
    w.back();
    cui_rect german = w.at("de", {0});
    german.w = 20;  // the button at its left end
    w.click(german);
    CHECK(w.settings().gui_language == "de");
    CHECK(i18n::active_language() == "de");
    CHECK(w.page->title() == "EyeTrackVR einrichten");
    CHECK(w.step() == WizardStep::Language);
    w.next();
    w.next();
    CHECK(w.settings().gui_setup_mode == "bigscreen");
}

TEST_CASE("wizard: foveated rendering tools and the automatic switch") {
    Wizard w;
    w.foveation = true;
    w.webcams = {{0, "USB Camera", "a"}};
    w.open();
    w.next();
    w.pick_headset(1);
    w.next();
    REQUIRE(w.wait([&] {
        w.next();
        return w.step() == WizardStep::Foveation;
    }));
    const auto install = [&] { return w.at("###install", {4}); };
    REQUIRE(w.wait([&] { return install().w > 0; }));

    SUBCASE("a failed install can be tried again") {
        w.failure = dfr_setup::Failure::SystemFilesFailed;
        w.click(install());
        REQUIRE(w.wait([&] { return w.installs == 1; }));
        w.failure.reset();
        CHECK(w.wait([&] {
            if (w.installs == 1) w.click(install());
            return w.installs == 2;
        }));
        CHECK(w.wait([&] { return install().w == 0; }));  // nothing left to install
    }
    SUBCASE("an install goes on in the background, once") {
        w.go_on.clear();
        w.click(install());
        REQUIRE(w.wait([&] { return w.installs == 1; }));
        w.back();
        w.next();
        w.click(install());
        CHECK(w.installs == 1);
        w.go_on.set();
        CHECK(w.wait([&] { return install().w == 0; }));
    }
    SUBCASE("closing the app does not wait for an install") {
        w.go_on.clear();
        w.click(install());
        REQUIRE(w.wait([&] { return w.installs == 1; }));
        w.page.reset();
        CHECK(w.installing == 1);
    }
    SUBCASE("the automatic switch is on in a first setup and saved with Next") {
        CHECK(!w.settings().gui_dfr_auto_enable);
        w.next();
        CHECK(w.settings().gui_dfr_auto_enable);
    }
    SUBCASE("unticked it stays off") {
        w.tick("###auto");
        w.next();
        CHECK(!w.settings().gui_dfr_auto_enable);
    }
    SUBCASE("without support there is nothing to install or choose") {
        w.tick("###support");
        CHECK(!w.settings().gui_foveation_gaze);
        CHECK(w.wait([&] { return install().w == 0; }));
        w.next();
        CHECK(!w.settings().gui_dfr_auto_enable);
    }
}

TEST_CASE("wizard: without SteamVR only Quad-Views-Foveated is offered") {
    Wizard w;
    w.foveation = true;
    w.facts = {.has_routes = true, .runtime = "Virtual Desktop (VDXR)", .quad_views_installed = true};
    w.webcams = {{0, "USB Camera", "a"}};
    w.open();
    w.next();
    w.pick_headset(1);
    w.next();
    REQUIRE(w.wait([&] {
        w.next();
        return w.step() == WizardStep::Foveation;
    }));
    w.shot.frames(w.draw, 20);
    CHECK(w.at("###install", {4}).w == 0);
    CHECK(w.at("###auto", {4}, nullptr, kCheckbox).w == 0);
    w.next();
    CHECK(!w.settings().gui_dfr_auto_enable);
}
