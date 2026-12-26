// Both eyes together: sources, modes, saving, and running in the background

#include "camera/frame_eye.hpp"
#include "camera/psvr2_toolkit.hpp"
#include "core/calibration_state.hpp"
#include "core/i18n.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "fake_cameras.hpp"
#include "pipeline/tracking_controller.hpp"
#include "platform/private_files.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::pipeline_test;

namespace {

CaptureSource text(const char* source) { return std::string(source); }

struct Rig {
    private_files::TempDir dir{"etvr-pipeline-"};
    ConfigStore store{dir.path()};
    OscQueue osc{kOscQueueSize};
    FakeCameras cameras;
    double now = 100.0;
    ScanResults found{std::vector<UvcCamera>{}, std::vector<std::string>{}, std::vector<std::pair<std::string, std::string>>{}};
    bool steam_frame = false, psvr2 = false;
    std::vector<bool> timer;
    std::unique_ptr<TrackingController> tracking;

    Rig() { use_leap(store); }
    ~Rig() {
        cameras.released.set();
        tracking.reset();
        ui_thread::drain();
    }

    TrackingController& start(bool paused = false) {
        TrackingControllerDeps deps;
        deps.eye.camera = cameras.deps();
        deps.eye.processor.onnx = fake_leap;
        deps.searches = {[this] { return *found.uvc; }, [this] { return *found.network; }, [this](const auto&) { return *found.serial; }};
        deps.steam_frame = steam_frame;
        deps.psvr2_supported = psvr2;
        deps.timer_resolution = [this](bool high) { timer.push_back(high); };
        deps.clock = [this] { return now; };
        tracking = std::make_unique<TrackingController>(store, osc, std::move(deps), paused);
        return *tracking;
    }
    void connect(const char* left, const char* right) {
        tracking->set_field(EyeId::Left, left);
        tracking->set_field(EyeId::Right, right);
        tracking->apply_sources();
    }
    void scan() {
        bool done = false;
        tracking->scan([&](const SourceMap&, bool last) { done = last; });
        REQUIRE(wait_until([&] {
            ui_thread::drain();
            return done;
        }));
    }
    bool opens(std::vector<std::string> want) {
        std::sort(want.begin(), want.end());
        return wait_until([&] {
            auto got = cameras.opened();
            std::sort(got.begin(), got.end());
            return got == want;
        });
    }
    ConfigPtr saved() const {
        ConfigStore file(dir.path());
        file.load();
        return file.get();
    }
};

}  // namespace

// ---- Fields and modes

TEST_CASE("the setup mode to open with") {
    struct Case {
        const char* stored;
        CaptureSource left;
        bool steam_frame;
        const char* want;
    };
    for (const Case& c : {Case{"etvr", {}, false, "etvr"}, {"bigscreen", {}, false, "bigscreen"}, {"bigscreen", {}, true, "bigscreen"},
                          {"frame", {}, false, "etvr"}, {"frame", text("COM5"), true, "frame"}, {"etvr", {}, true, "frame"},
                          {"etvr", text("COM5"), true, "etvr"}, {"advanced", {}, false, "etvr"}}) {
        CAPTURE(c.stored);
        CAPTURE(c.steam_frame);
        Config config;
        config.settings.gui_setup_mode = c.stored;
        config.left_eye.capture_source = c.left;
        CHECK(startup_setup_mode(config, c.steam_frame) == c.want);
    }
}

TEST_CASE("a new mode keeps only the sources that work in it") {
    const SourceMap labels{{psvr2::kLabel, psvr2::kSource}};
    const SourceFields frame{kFrameLeftSource, kFrameRightSource}, usual{" COM5", "Cam"}, toolkit{psvr2::kLabel, psvr2::kSource};
    CHECK(fields_for_mode("frame", usual, labels) == frame);
    CHECK(fields_for_mode("etvr", frame, labels) == SourceFields{});
    CHECK(fields_for_mode("bigscreen", frame, labels) == SourceFields{});
    CHECK(fields_for_mode("etvr", toolkit, labels) == SourceFields{});
    CHECK(fields_for_mode("bigscreen", toolkit, labels) == toolkit);
    CHECK(fields_for_mode("etvr", usual, labels) == SourceFields{"COM5", "Cam"});
}

TEST_CASE("a webcam at a new address moves the fields that are on it") {
    const std::string old = "uvc:Cam@old", moved = "uvc:Cam@new";
    struct Case {
        SourceFields fields;
        EyeId eye;
        SourceFields want;
        bool left, right;
    };
    for (const Case& c : {Case{{old, "COM5"}, EyeId::Left, {moved, "COM5"}, true, false},
                          {{old, old}, EyeId::Right, {moved, moved}, true, true},
                          {{"COM5", old}, EyeId::Left, {"COM5", old}, false, false},
                          {{"uvc:Other@x", ""}, EyeId::Left, {"uvc:Other@x", ""}, false, false}}) {
        CAPTURE(c.fields.left);
        CAPTURE(c.fields.right);
        SourceFields fields = c.fields;
        SourceMap labels;
        const ReboundEyes got = rebind_fields(fields, labels, c.eye, moved);
        CHECK(fields == c.want);
        CHECK((got.left == c.left && got.right == c.right));
    }
    // Its label goes on naming it
    SourceFields fields{"Cam", ""};
    SourceMap labels{{"Cam", old}};
    CHECK(rebind_fields(fields, labels, EyeId::Left, moved).left);
    CHECK(fields.left == "Cam");
    CHECK(*labels.source_of("Cam") == moved);
}

// ---- Connect

TEST_CASE("connecting starts the cameras of the fields and stores them") {
    Rig rig;
    TrackingController& tracking = rig.start();
    CHECK_FALSE(tracking.any_started());
    rig.connect("a.mp4", "b.mp4");
    CHECK(rig.opens({"a.mp4", "b.mp4"}));
    CHECK(tracking.started_eyes().size() == 2);
    CHECK(tracking.calibration_eyes().at(0)->eye_id() == EyeId::Right);
    ConfigPtr saved = rig.saved();
    CHECK(saved->left_eye.capture_source == text("a.mp4"));
    CHECK(saved->right_eye.capture_source == text("b.mp4"));
    CHECK((saved->eye_display_id == EyeId::Both && saved->settings.tracker_single_eye == 0));

    tracking.apply_sources();  // the same again: they go on
    CHECK(rig.cameras.opened().size() == 2);

    rig.connect("", "b.mp4");
    CHECK(rig.opens({"a.mp4", "b.mp4", "b.mp4"}));
    CHECK_FALSE(tracking.eye(EyeId::Left).started());
    saved = rig.saved();
    CHECK_FALSE(has_source(saved->left_eye.capture_source));
    CHECK((saved->eye_display_id == EyeId::Right && saved->settings.tracker_single_eye == 2));

    rig.connect("c.mp4", "c.mp4");
    CHECK(rig.opens({"a.mp4", "b.mp4", "b.mp4", "c.mp4"}));
    CHECK(tracking.started_eyes().size() == 2);
    CHECK(rig.cameras.open_now == 1);
    CHECK(rig.saved()->eye_display_id == EyeId::Both);

    tracking.stop(5.0);
    CHECK_FALSE(tracking.any_started());
    CHECK(rig.cameras.open_now == 0);
    CHECK(rig.timer.back() == false);
    rig.connect("d.mp4", "");
    CHECK_FALSE(tracking.any_started());  // the app is ending
}

TEST_CASE("swapping the eyes' cameras opens none before the other eye has closed it") {
    Rig rig;
    rig.cameras.slow_to_close = "a.mp4";
    rig.start();
    rig.connect("a.mp4", "b.mp4");
    REQUIRE(wait_until([&] { return rig.cameras.open_now == 2; }));
    rig.connect("b.mp4", "a.mp4");
    CHECK(rig.opens({"a.mp4", "a.mp4", "b.mp4", "b.mp4"}));
    CHECK(rig.cameras.clashes == 0);
}

TEST_CASE("a network camera that does not answer never holds up the window") {
    Rig rig;
    TrackingController& tracking = rig.start();
    rig.cameras.open_hangs = true;
    rig.connect("http://127.0.0.1/", "");
    REQUIRE(wait_until([&] { return rig.cameras.opened().size() == 1; }));
    double started = now_s();
    rig.connect("http://127.0.0.2/", "");
    CHECK(now_s() - started < 0.5);
    started = now_s();
    tracking.stop(5.0);
    CHECK(now_s() - started < 0.5);
    rig.cameras.released.set();
    CHECK(wait_until([&] { return rig.cameras.open_now == 0; }));  // what opened after all is closed
}

TEST_CASE("in Bigscreen mode the right eye uses the left one's source") {
    Rig rig;
    TrackingController& tracking = rig.start();
    tracking.set_setup_mode("bigscreen");
    CHECK(rig.saved()->settings.gui_setup_mode == "bigscreen");
    CHECK(rig.saved()->settings.gui_model_variant == "BSB");
    rig.connect("both.mp4", "old.mp4");
    CHECK(tracking.fields().right == "both.mp4");
    CHECK(rig.opens({"both.mp4"}));
    CHECK(tracking.started_eyes().size() == 2);
}

TEST_CASE("a webcam that comes back at another address keeps its eye and is saved a moment later") {
    Rig rig;
    TrackingController& tracking = rig.start();
    rig.cameras.webcams = {{1, "Eye Cam", "new"}};
    rig.connect("uvc:Eye Cam@old", "b.mp4");
    REQUIRE(wait_until([&] {
        tracking.tick();
        return tracking.fields().left == "uvc:Eye Cam@new";
    }));
    CHECK(rig.saved()->left_eye.capture_source == text("uvc:Eye Cam@old"));
    rig.now += 0.5;
    tracking.tick();
    CHECK(rig.saved()->left_eye.capture_source == text("uvc:Eye Cam@new"));
    const auto opened = rig.cameras.opened().size();
    tracking.apply_sources();
    CHECK(rig.cameras.open_now == 2);
    CHECK(rig.cameras.opened().size() == opened);
}

TEST_CASE("edits that come in bursts are saved once they pause, or at the end") {
    Rig rig;
    TrackingController& tracking = rig.start();
    const auto edit = [&](int angle) {
        rig.store.edit([&](Config& config) { config.left_eye.rotation_angle = angle; });
        tracking.save_soon();
    };
    edit(10);
    rig.now += 0.3;
    edit(20);
    rig.now += 0.3;
    tracking.tick();
    CHECK(rig.saved()->left_eye.rotation_angle == 0);
    rig.now += 0.2;
    tracking.tick();
    CHECK(rig.saved()->left_eye.rotation_angle == 20);
    edit(30);
    tracking.stop(1.0);
    CHECK(rig.saved()->left_eye.rotation_angle == 30);
}

// ---- Scan

TEST_CASE("a scan puts names on the fields") {
    Rig rig;
    rig.store.edit([](Config& config) {
        config.left_eye.capture_source = std::string("uvc:Eye Cam@a");
        config.right_eye.capture_source = std::string("COM5");
    });
    TrackingController& tracking = rig.start();
    CHECK(tracking.fields() == SourceFields{"uvc:Eye Cam@a", "COM5"});
    rig.found.uvc = {{0, "Eye Cam", "a"}};
    rig.found.serial = {std::pair<std::string, std::string>("Tracker (COM5)", "COM5")};
    rig.scan();
    CHECK(tracking.fields() == SourceFields{"Eye Cam", "Tracker (COM5)"});
    CHECK(tracking.source_choices() == std::vector<std::string>{"", "Tracker (COM5)", "Eye Cam"});
    tracking.apply_sources();
    CHECK(rig.store.get()->left_eye.capture_source == text("uvc:Eye Cam@a"));

    // Unplugged: the field still names that camera
    rig.found.uvc = {{0, "Eye Cam", "b"}, {1, "Eye Cam", "c"}};
    rig.scan();
    CHECK(tracking.fields().left == "uvc:Eye Cam@a");
    tracking.set_sources(text("uvc:Eye Cam@c"), {});
    CHECK(tracking.fields() == SourceFields{"Eye Cam (2)", ""});
}

// ---- The wizard

TEST_CASE("the wizard's headset sets the mode, the model and upright cameras") {
    Rig rig;
    TrackingController& tracking = rig.start();
    CHECK(tracking.headsets() == std::vector<std::string_view>{"etvr", "bigscreen", "psvr"});
    rig.store.edit([](Config& config) {
        config.left_eye.rotation_angle = 90;
        config.right_eye.next_flip_h = true;
    });
    tracking.choose_headset("etvr");
    CHECK(rig.saved()->left_eye.rotation_angle == 90);
    tracking.choose_headset("psvr");
    CHECK(tracking.headset() == "psvr");
    CHECK(tracking.setup_mode() == "bigscreen");
    ConfigPtr saved = rig.saved();
    CHECK(saved->settings.gui_model_variant == "PSVR");
    CHECK(saved->settings.gui_model_variant_user_set);
    CHECK((saved->left_eye.rotation_angle == 0 && !saved->right_eye.next_flip_h));
    tracking.choose_headset("bigscreen");
    CHECK(tracking.headset() == "bigscreen");
    saved = rig.saved();
    CHECK((saved->settings.gui_model_variant == "BSB" && !saved->settings.gui_model_variant_user_set));
}

TEST_CASE("a model the user picked stays when the mode changes") {
    Rig rig;
    rig.store.update({{"gui_model_variant", "ETVR XL"}, {"gui_model_variant_user_set", true}});
    rig.start().set_setup_mode("bigscreen");
    CHECK(rig.store.get()->settings.gui_model_variant == "ETVR XL");
}

TEST_CASE("the end of the wizard is remembered, and a PSVR2 gets its source") {
    Rig rig;
    rig.psvr2 = true;
    TrackingController& tracking = rig.start();
    tracking.choose_headset("psvr");
    tracking.finish_setup();
    CHECK(rig.saved()->settings.gui_setup_wizard_done);
    CHECK(rig.saved()->left_eye.capture_source == text(psvr2::kSource));
    CHECK(tracking.fields() == SourceFields{psvr2::kLabel, psvr2::kLabel});
}

TEST_CASE("the Steam Frame starts with its own cameras") {
    Rig rig;
    rig.steam_frame = true;
    TrackingController& tracking = rig.start();
    CHECK(tracking.setup_mode() == "frame");
    CHECK(tracking.fields() == SourceFields{kFrameLeftSource, kFrameRightSource});
    CHECK(tracking.headsets().back() == "frame");
}

// ---- Background, cropping, recenter

TEST_CASE("in the background the cameras run while a game does") {
    i18n::init("en");
    Rig rig;
    rig.store.edit([](Config& config) {
        config.settings.gui_background_mode = true;
        config.left_eye.capture_source = std::string("a.mp4");
    });
    TrackingController& tracking = rig.start(true);
    std::string game;
    int asked = 0;
    const auto tick = [&](bool window = false, bool force = false) {
        return tracking.background_tick(window, [&] { return ++asked, game; }, force);
    };
    CHECK(tick());
    CHECK_FALSE(tick());  // once a second is enough
    CHECK(asked == 1);
    tracking.apply_sources();
    CHECK_FALSE(tracking.any_started());
    const std::string waiting = tracking.background_status();

    game = "Half-Life: Alyx";
    rig.now += 1;
    CHECK(tick());
    CHECK_FALSE(tracking.paused());
    CHECK(rig.opens({"a.mp4"}));
    CHECK(tracking.background_status().find(game) != std::string::npos);
    game.clear();
    rig.now += 10;
    tick();
    CHECK(tracking.any_started());
    rig.now += 15;
    tick();
    CHECK((tracking.paused() && !tracking.any_started()));
    CHECK(tracking.background_status() == waiting);
    CHECK(rig.cameras.open_now == 0);
    CHECK(tick(true, true));  // the user opened the window
    CHECK(tracking.any_started());
}

TEST_CASE("cropping is for one eye at a time, and ends when NEXT is selected") {
    Rig rig;
    TrackingController& tracking = rig.start();
    tracking.set_cropping(EyeId::Left);
    CHECK(tracking.eye(EyeId::Left).in_roi_mode());
    tracking.set_cropping(EyeId::Right);
    CHECK((!tracking.eye(EyeId::Left).in_roi_mode() && tracking.eye(EyeId::Right).in_roi_mode()));
    tracking.tick();
    CHECK(tracking.cropping() == EyeId::Right);
    rig.store.update({{"gui_NEXT", true}});
    tracking.tick();
    CHECK_FALSE(tracking.cropping());
    CHECK_FALSE(tracking.eye(EyeId::Right).in_roi_mode());
}

TEST_CASE("choosing NEXT ends LEAP's calibration on the screen") {
    Rig rig;
    TrackingController& tracking = rig.start();
    rig.connect("a.mp4", "b.mp4");
    tracking.start_calibration();
    REQUIRE(wait_until([&] { return tracking.calibration_running(); }));
    tracking.tick();
    CHECK(tracking.calibration_running());
    rig.store.update({{"gui_NEXT", true}, {"gui_LEAP", false}});
    tracking.tick();
    CHECK_FALSE(tracking.calibration_running());
    CHECK(tracking.recenter_available());
}

TEST_CASE("an eye being cropped still gets camera pictures after its source changed") {
    Rig rig;
    TrackingController& tracking = rig.start();
    EyeRuntime& left = tracking.eye(EyeId::Left);
    rig.connect("a.mp4", "b.mp4");
    tracking.set_cropping(EyeId::Left);
    CHECK(wait_until([&] { return left.take_roi_frame().has_value(); }));
    rig.connect("c.mp4", "c.mp4");
    CHECK(rig.opens({"a.mp4", "b.mp4", "c.mp4"}));
    while (left.take_roi_frame()) {}  // from before the change
    CHECK(wait_until([&] { return left.take_roi_frame().has_value(); }, 3));
    rig.connect("a.mp4", "b.mp4");
    while (left.take_roi_frame()) {}
    CHECK(wait_until([&] { return left.take_roi_frame().has_value(); }, 3));
}

TEST_CASE("recenter: one request for both eyes, not during a calibration, and a message without an eye") {
    Rig rig;
    TrackingController& tracking = rig.start();
    std::vector<std::string> told;
    calibration_state::set_user_notifier([&](std::string_view key) { told.emplace_back(key); });
    CHECK(tracking.recenter_available());
    tracking.press_recenter();
    CHECK(told == std::vector<std::string>{"status.no_camera"});
    CHECK_FALSE(rig.store.get()->settings.gui_recenter_eyes);

    // Without a frame nothing answers
    rig.cameras.hang = true;
    rig.connect("a.mp4", "b.mp4");
    const int id = calibration_state::recenter_id();
    tracking.press_recenter();
    CHECK(calibration_state::recenter_id() == id + 1);
    CHECK(told.size() == 1);
    {
        const calibration_state::OverlayRunGuard run(calibration_state::OverlayRun::Refine);
        CHECK_FALSE(tracking.recenter_available());
        rig.store.edit([](Config& config) { config.settings.gui_recenter_eyes = false; });
        tracking.press_recenter();
        CHECK(calibration_state::recenter_id() == id + 1);
    }
    CHECK(tracking.recenter_available());
    // A Quest's gaze can only be centred with NEXT
    rig.store.edit([](Config& config) { config.left_eye.capture_source = config.right_eye.capture_source = std::string("hmd://left"); });
    CHECK_FALSE(tracking.recenter_available());
    rig.store.edit([](Config& config) { config.settings.gui_NEXT = true; });
    CHECK(tracking.recenter_available());
    calibration_state::set_user_notifier(nullptr);
}
