#include "next/next_model.hpp"

#include <set>

#include <opencv2/imgproc.hpp>

#include "core/clock.hpp"
#include "next/next_helpers.hpp"
#include "next/next_input.hpp"
#include "next/next_session.hpp"
#include "next/next_stereo_model.hpp"

using namespace etvr;
using namespace etvr::next_test;

namespace {

constexpr const char* kShipped = "assets/models/NEXT_ETVR_122126.onnx";

}  // namespace

TEST_CASE("the settings pick a headset's model and size") {
    CHECK(compose_variant("BSB", "LITE") == "BSB LITE");
    CHECK(compose_variant("PSVR", "large") == "PSVR LARGE");
    CHECK(compose_variant("tobii", "XL") == "PSVR XL");
    CHECK(compose_variant("PSVR/TOBII", "NANO") == "PSVR");
    CHECK(compose_variant("bogus", "bogus") == "ETVR");
    CHECK(split_variant("  ") == ModelVariant{"ETVR", "NORMAL"});

    Settings settings;
    CHECK(variant_from_settings(settings) == "ETVR");
    settings.gui_model_variant = "BSB";
    settings.gui_model_size = "XL";
    CHECK(variant_from_settings(settings) == "BSB XL");
    settings.gui_model_variant = "PSVR LITE";  // older settings have both in one
    settings.gui_model_size = "";
    CHECK(variant_from_settings(settings) == "PSVR LITE");
    CHECK(model_gaze_range_deg(settings).yaw == 35.6);
    settings.gui_model_variant = "BSB XL";
    CHECK(model_gaze_range_deg(settings).yaw == 30.5);
}

TEST_CASE("every size has a shipped file, and a missing one falls back") {
    std::set<std::string> files;
    for (const auto hmd : kHmdTypes) {
        for (const auto size : kModelSizes) {
            const std::string variant = compose_variant(hmd, size);
            const auto file = stereo_model_file(variant);
            REQUIRE(file);
            CHECK(*file == model_file_for_variant(variant));
            files.insert(*file);
        }
        const std::string full = model_file_for_variant(hmd);
        const ModelExists only_full = [&](const std::string& path) { return path == full; };
        for (const auto size : kModelSizes) CHECK(model_file_for_variant(compose_variant(hmd, size), only_full) == full);
        const ModelExists nothing = [](const std::string&) { return false; };
        CHECK(model_file_for_variant(hmd, nothing) == full);
        CHECK_FALSE(stereo_model_file(hmd, nothing));
    }
    CHECK(files.size() == 11);
    CHECK(model_file_for_variant("PSVR XL") == model_file_for_variant("PSVR LARGE"));
    CHECK(model_file_for_variant("BSB LITE") == "assets/models/NEXT_BSB_121926.fp16.onnx");
}

TEST_CASE("a calibration is named after the model, whatever its precision and folder") {
    CHECK(calibration_model_name(model_file_for_variant("ETVR LITE")) == "NEXT_ETVR_122126.onnx");
    CHECK(calibration_model_name(R"(C:\app\assets\models\NEXT_XL_BSB_121926.onnx)") == "NEXT_XL_BSB_121926.onnx");
    CHECK_FALSE(calibration_model_name(""));
}

TEST_CASE("one eye alone gives Python's numbers with a shipped model") {
    const Json golden = load_golden("models.json");
    for (const EyeId eye : {EyeId::Left, EyeId::Right}) {
        const std::string name = eye == EyeId::Left ? "left" : "right";
        double now = 100.0;
        NextRunner runner("ETVR", false, eye, load_next_session(kShipped, false, "NEXT ETVR"), [&] { return now; });
        CHECK_FALSE(runner.raw_gaze());
        size_t row = 0;
        const Json& want = golden["etvr_" + name];
        for (const Json& event : golden["events"]) {
            now = event[0];
            if (event[1] != "submit" || event[2] != name) continue;
            CAPTURE(row);
            REQUIRE(row < want.size());
            const NextEyeOutput out = runner.run(picture(240, event[4]), 0.003162, 1.525);
            check_near(std::array{out.gaze_x, out.gaze_y, out.eyebrow, out.eyelid, out.squeeze}, want[row][0], 2e-4, "output");
            check_near(std::array{runner.raw_gaze()->x, runner.raw_gaze()->y}, want[row][1], 2e-4, "raw gaze");
            REQUIRE(runner.pupil());
            CHECK(std::abs(*runner.pupil() - want[row][2].get<double>()) <= 2e-4);
            ++row;
        }
        CHECK(row == want.size());
    }
}

TEST_CASE("a model that takes several normalized pictures gets the ones Python gives it") {
    const Json golden = load_golden("models.json")["input"];

    auto shared = fake_model(18, 8, std::vector<float>(12, 0.0f));
    shared->metadata = {{"hybrid", "per-eye-gaze"}, {"temporal_frames", "3"}, {"frame_stride", "2"}};
    double now = 5.0;
    StereoNextCoordinator coordinator(NextSession("m", std::make_unique<FakeSession>(shared)), {[&] { return now; }, 0.0});
    auto one_eye = fake_model(9, 8, std::vector<float>(5, 0.0f));
    one_eye->metadata = {{"temporal_frames", "3"}, {"frame_stride", "2"}};
    NextRunner runner("ETVR", false, EyeId::Left, NextSession("m", std::make_unique<FakeSession>(one_eye)), [&] { return now; });

    for (const Json& pose : golden["poses"]) {
        now += 0.01;
        coordinator.submit(EyeId::Left, picture(24, pose), std::nullopt);
        coordinator.run(EyeId::Left, 0.003, 1.5);
        runner.run(picture(24, pose));
    }
    check_near(shared->input, golden["shared"], 1e-6, "shared input");
    check_near(one_eye->input, golden["one_eye"], 1e-6, "one eye's input");

    // Nothing of the frames before a reset is left
    runner.reset_history();
    runner.run(picture(24, 4, 10, 9));
    const auto picture_size = static_cast<std::ptrdiff_t>(one_eye->input.size() / 3);
    const auto begin = one_eye->input.begin();
    CHECK(std::equal(begin, begin + picture_size, begin + picture_size));
    CHECK(std::equal(begin, begin + picture_size, begin + 2 * picture_size));
}

TEST_CASE("a model of one eye keeps its own y") {
    double now = 5.0;
    auto model = fake_model(3, 8, {0.1f, 0.2f, 0.3f, 0.4f, 0.65f});
    NextRunner runner("ETVR", false, EyeId::Right, NextSession("m", std::make_unique<FakeSession>(model)), [&] { return now; });
    NextEyeOutput out;
    for (int i = 0; i < 300; ++i, now += 0.01) out = runner.run(picture(8, 4, 4, 3), 10.0, 0.0);
    check_near(std::array{out.gaze_x, out.gaze_y, out.eyebrow, out.eyelid, out.squeeze}, {0.4, 0.65, 0.1, 0.2, 0.3}, 1e-2, "output");
    CHECK(runner.raw_gaze()->y == 0.65f);
    CHECK_FALSE(runner.pupil());
}

TEST_CASE("files that are no NEXT model are refused when they load") {
    const auto load = [](std::shared_ptr<FakeModel> model) {
        return NextSession("m.onnx", std::make_unique<FakeSession>(std::move(model)));
    };
    const auto session = load(fake_model(3, 8, std::vector<float>(5)));
    CHECK(session.info().gaze_space == "norm");
    CHECK_FALSE(session.info().has_pupil);
    CHECK_THROWS_AS(load(fake_model(3, 8, std::vector<float>(7))), std::runtime_error);
    auto flat = fake_model(3, 8, std::vector<float>(5));
    flat->inputs[0].shape = {-1, 192};
    CHECK_THROWS_AS(load(flat), std::runtime_error);
    CHECK_THROWS_AS(StereoNextCoordinator(load(fake_model(3, 8, std::vector<float>(5)))), std::runtime_error);
    CHECK_THROWS_AS(NextRunner("ETVR", false, EyeId::Left, load(fake_model(6, 8, std::vector<float>(8))), now_s), std::runtime_error);
}
