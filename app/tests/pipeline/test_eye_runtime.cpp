// One eye's threads: starting, stopping and sharing a camera, and what the UI shows of it
#include <set>

#include "camera/frame_eye.hpp"
#include "core/calibration_state.hpp"
#include "doctest.h"
#include "fake_cameras.hpp"
#include "pipeline/eye_runtime.hpp"
#include "platform/private_files.hpp"
#include "platform/sound.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::pipeline_test;

namespace {

struct Rig {
    private_files::TempDir dir{"etvr-pipeline-"};
    ConfigStore store{dir.path()};
    OscQueue osc{kOscQueueSize};
    FakeCameras cameras;
    EyeRuntime left{EyeId::Left, store, osc, {cameras.deps(), {.onnx = fake_leap}}};
    EyeRuntime right{EyeId::Right, store, osc, {cameras.deps(), {.onnx = fake_leap}}};

    Rig() {
        use_leap(store);
        set_source(EyeId::Left, "left.mp4");
        set_source(EyeId::Right, "right.mp4");
    }
    ~Rig() { cameras.released.set(); }

    void set_source(EyeId eye, CaptureSource source) {
        store.edit([&](Config& config) { config.eye(eye).capture_source = std::move(source); });
    }
    // The eyes that send within some time, until all of want did
    bool sends(const std::set<EyeId>& want, double seconds = 10.0) {
        osc.clear();
        std::set<EyeId> seen;
        return wait_until(
            [&] {
                while (const auto message = osc.try_pop())
                    if (const auto* info = std::get_if<EyeInfoMessage>(&*message)) seen.insert(info->eye);
                return std::includes(seen.begin(), seen.end(), want.begin(), want.end());
            },
            seconds);
    }
};

}  // namespace

// ---- What the UI shows

TEST_CASE("the status line says what an eye waits for") {
    using C = CameraState;
    const auto status = [](CaptureSource source, C camera, const std::function<void(EyeStatusInput&)>& change = {}) {
        EyeStatusInput in;
        in.source = std::move(source);
        in.camera = camera;
        if (change) change(in);
        return std::string(eye_status_key(in));
    };
    const std::string quest = "hmd://left", frame = kFrameLeftSource;
    CHECK(status({}, C::Connected) == "camera.status_no_camera");
    CHECK(status(0, C::Connecting) == "camera.status_connecting");
    CHECK(status(0, C::Disconnected) == "camera.status_reconnecting");
    CHECK(status(0, C::Connected).empty());
    CHECK(status(0, C::Connected, [](auto& in) { in.calibrating = true; }) == "camera.status_calibration");
    for (const C camera : {C::Connecting, C::Disconnected})
        CHECK(status(0, camera, [](auto& in) { in.usb_conflict = true; }) == "camera.status_usb_conflict");

    const auto no_crop = [](auto& in) { in.has_roi = false; };
    CHECK(status(0, C::Connected, no_crop) == "camera.status_awaiting_crop");
    CHECK(status(0, C::Connecting, no_crop) == "camera.status_connecting");
    CHECK(status(0, C::Connected, [](auto& in) { in.has_roi = false, in.next = true; }).empty());

    const auto next = [](auto& in) { in.next = true; };
    CHECK(status(quest, C::Connected) == "camera.status_quest_needs_next");
    CHECK(status(quest, C::Disconnected, next) == "camera.status_quest_waiting");
    CHECK(status(quest, C::Connected, next) == "camera.status_quest_tracking");
    CHECK(status(quest, C::Connected, [](auto& in) { in.next = in.quest_model_mismatch = true; }) == "camera.status_quest_model");

    CHECK(status(frame, C::Connecting, [](auto& in) { in.frame_eyes.waiting = true; }) == "camera.status_frame_waiting");
    CHECK(status(frame, C::Disconnected, [](auto& in) { in.frame_eyes.eye_tracking_off = in.frame_eyes.not_ready = true; }) ==
          "camera.status_frame_eye_tracking_off");
    CHECK(status(frame, C::Disconnected, [](auto& in) { in.frame_eyes.not_ready = true; }) == "camera.status_frame_not_ready");
    CHECK(status(0, C::Disconnected, [](auto& in) { in.frame_eyes.not_ready = true; }) == "camera.status_reconnecting");
    CHECK(status("psvr2://", C::Disconnected, [](auto& in) { in.psvr2 = Psvr2Problem::NoToolkit; }) == "camera.status_psvr2_no_toolkit");
}

TEST_CASE("the numbers under the picture") {
    CHECK(format_fps(59.6) == "60 fps");
    CHECK(format_latency(4.24) == "4.2 ms");
    CHECK(format_latency(10.4) == "10 ms");
}

TEST_CASE("the readout follows the eye: connecting, tracking, waiting for a crop area") {
    Rig rig;
    CHECK(rig.left.readout().status_key == "camera.status_connecting");
    rig.left.start();
    REQUIRE(rig.sends({EyeId::Left}));
    REQUIRE(wait_until([&] { return rig.left.readout().fps.value_or(0) > 0; }));
    EyeReadout readout = rig.left.readout();
    CHECK(readout.status_key.empty());
    CHECK(readout.latency_ms.value_or(0) > 0);
    CHECK((readout.show_output && !readout.needs_crop));
    CHECK(rig.left.camera_state() == CameraState::Connected);

    rig.store.edit([](Config& config) { set_roi(config.left_eye, {}); });
    readout = rig.left.readout();
    CHECK(readout.status_key == "camera.status_awaiting_crop");
    CHECK((!readout.show_output && readout.needs_crop && !readout.fps));
    rig.left.set_roi_mode(true);
    CHECK_FALSE(rig.left.readout().needs_crop);

    rig.set_source(EyeId::Left, {});
    CHECK_FALSE(rig.left.camera_state());
    CHECK(rig.left.readout().status_key == "camera.status_no_camera");
}

TEST_CASE("cropping mode shows whole frames while tracking goes on") {
    Rig rig;
    rig.store.edit([](Config& config) { set_roi(config.left_eye, {60, 60, 120, 120}); });
    rig.left.start();
    REQUIRE(rig.sends({EyeId::Left}));
    CHECK_FALSE(rig.left.take_roi_frame());
    rig.left.set_roi_mode(true);
    std::optional<cv::Mat> frame;
    REQUIRE(wait_until([&] { return (frame = rig.left.take_roi_frame()).has_value(); }));
    CHECK(frame->size() == cv::Size(240, 240));
    CHECK(rig.sends({EyeId::Left}));
    rig.left.set_roi_mode(false);
    sleep_s(0.03);
    CHECK_FALSE(rig.left.take_roi_frame());
}

// ---- Start and stop

TEST_CASE("an eye starts once, stops, and starts again") {
    Rig rig;
    rig.left.start();
    rig.left.start();
    CHECK(rig.left.started());
    REQUIRE(rig.sends({EyeId::Left}));
    rig.left.stop();
    CHECK_FALSE(rig.left.started());
    CHECK(rig.cameras.open_now == 0);
    CHECK_FALSE(rig.sends({EyeId::Left}, 0.05));
    rig.left.start();
    CHECK(rig.sends({EyeId::Left}));
    CHECK(rig.cameras.opened() == std::vector<std::string>{"left.mp4", "left.mp4"});
}

TEST_CASE("an eye that starts again does not send the last run's frames") {
    Rig rig;
    rig.store.edit([](Config& config) { set_roi(config.left_eye, {}); });  // the frames wait for a crop area
    rig.left.start();
    REQUIRE(wait_until([&] { return rig.left.camera_state() == CameraState::Connected; }));
    sleep_s(0.05);
    rig.left.stop();
    rig.store.edit([](Config& config) { set_roi(config.left_eye, {0, 0, 240, 240}); });
    rig.cameras.hang = true;
    rig.left.start();
    REQUIRE(wait_until([&] { return rig.cameras.hanging == 1; }));
    CHECK_FALSE(rig.osc.pop_for(0.1));
}

TEST_CASE("one camera feeds both eyes, whichever starts first") {
    for (const bool shared_first : {false, true}) {
        CAPTURE(shared_first);
        Rig rig;
        rig.set_source(EyeId::Left, "right.mp4");
        if (shared_first) rig.left.start_shared(rig.right);
        rig.right.start();
        if (!shared_first) rig.left.start_shared(rig.right);
        CHECK(rig.sends({EyeId::Left, EyeId::Right}));
        CHECK(&rig.left.camera() == &rig.right.camera());
        CHECK(rig.left.camera_state() == CameraState::Connected);
        CHECK(rig.cameras.opened().size() == 1);

        // The left eye alone goes to a camera of its own
        rig.set_source(EyeId::Left, "left.mp4");
        rig.left.stop();
        CHECK(rig.sends({EyeId::Right}));
        rig.left.start();
        CHECK(rig.sends({EyeId::Left, EyeId::Right}));
        CHECK(&rig.left.camera() != &rig.right.camera());
    }
}

TEST_CASE("after a camera driver that hangs, the eye starts once that has returned") {
    Rig rig;
    rig.cameras.hang = true;
    rig.left.start();
    REQUIRE(wait_until([&] { return rig.cameras.hanging == 1; }));
    rig.left.stop(0.01);
    CHECK_FALSE(rig.left.started());

    SUBCASE("it never has two camera loops") {
        rig.left.start();
        rig.left.start();
        CHECK_FALSE(rig.left.started());
        sleep_s(0.1);
        CHECK(rig.cameras.opened().size() == 1);
        rig.cameras.hang = false;
        rig.cameras.released.set();
        CHECK(wait_until([&] { return rig.left.started(); }));
        CHECK(rig.sends({EyeId::Left}));
        CHECK(rig.cameras.opened().size() == 2);
        CHECK(rig.cameras.open_now == 1);
    }
    SUBCASE("a stop in between holds") {
        rig.left.start();
        const double before = now_s();
        rig.left.stop(5.0);
        CHECK(now_s() - before < 2.0);  // there is nothing new to wait for
        rig.cameras.hang = false;
        rig.cameras.released.set();
        REQUIRE(wait_until([&] { return rig.cameras.open_now == 0; }));
        CHECK_FALSE(rig.sends({EyeId::Left}, 0.1));
        CHECK(rig.cameras.opened().size() == 1);
    }
}

// ---- Calibration

TEST_CASE("a recenter is refused while the eyes follow dots") {
    Rig rig;
    std::vector<std::string> played;
    set_sound_hook([&](const std::filesystem::path& wav) { played.push_back(wav.filename().string()); });
    const auto asked = [&] {
        bool open = false;
        rig.store.edit([&](Config& config) { open = std::exchange(config.settings.gui_recenter_eyes, false); });
        return open;
    };
    rig.left.osc_recenter({OscArg(false)});
    CHECK_FALSE(asked());
    rig.left.osc_recenter({OscArg(true)});
    CHECK(asked());

    rig.left.recalibrate_eyes();
    CHECK(played == std::vector<std::string>{"start.wav"});
    CHECK(rig.left.calibrating());
    CHECK_FALSE(rig.right.calibrating());
    rig.left.recenter_eyes();
    CHECK_FALSE(asked());
    rig.left.processor().stop_calibration();
    rig.left.recenter_eyes();
    CHECK(asked());
    {
        const calibration_state::OverlayRunGuard run(calibration_state::OverlayRun::Smartcal);
        CHECK(rig.right.calibrating());
        rig.right.osc_recenter({OscArg(true)});
        CHECK_FALSE(asked());
    }
    set_sound_hook({});
}
