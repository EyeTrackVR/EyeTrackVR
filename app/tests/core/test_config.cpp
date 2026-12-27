#include <atomic>
#include <random>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/config.hpp"
#include "doctest.h"

using namespace etvr;
namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("etvr-config-" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { fs::remove_all(path); }
};

}  // namespace

TEST_CASE("settings survive a save and a load") {
    TempDir dir;
    ConfigStore store(dir.path);
    store.edit([](Config& c) {
        c.left_eye.capture_source = 0;
        c.right_eye.capture_source = "uvc:Kamera é@1";
        c.left_eye.calib_evecs = {{{1.0, 0.5}, {-0.5, 1.0}}};
        c.left_eye.calibration_points = {{{1.0, std::nullopt}}};
        c.left_eye.next_crop = std::array<double, 4>{0.1, 0.2, 0.3, 0.4};
        c.settings.gui_dfr_games = Json{{"steam.app.1", {{"enabled", true}}}};
        c.settings.gui_language = "de";
        c.settings.gui_gpu_drawing = !c.settings.gui_gpu_drawing;
    }, true);
    ConfigStore again(dir.path);
    again.load();
    CHECK(to_json(*again.get()) == to_json(*store.get()));
    CHECK(has_source(again.get()->left_eye.capture_source));
}

TEST_CASE("the GPU is used only when the user chose it in this app") {
    CHECK_FALSE(Settings{}.gui_use_gpu);
    CHECK_FALSE(Settings{}.gui_gpu_drawing);
    Json data = {{"settings", {{"gui_use_gpu", true}}}};  // as the Python app saves it
    CHECK_FALSE(config_from_json(data).settings.gui_use_gpu);
    data["settings"]["gui_tracking_device"] = "auto";
    CHECK(config_from_json(data).settings.gui_use_gpu);
}

TEST_CASE("the face camera needs an explicit opt-in and has no eye calibration") {
    const Json defaults = to_json(Config{});
    CHECK_FALSE(defaults.contains("face_camera"));
    CHECK_FALSE(defaults["settings"].contains("gui_face_tracking"));
    Json data = {{"face_camera", {{"capture_source", 0}, {"rotation_angle", 90}, {"next_flip_v", true}, {"next_crop", {0, 0, 0.4, 1}}}}};
    for (const Json& off : {Json(false), Json("false"), Json(1), Json(nullptr)}) {
        data["settings"]["gui_face_tracking"] = off;
        CHECK(to_json(config_from_json(data)) == defaults);
    }
    data["settings"]["gui_face_tracking"] = true;
    Config config = config_from_json(data);
    const Config before = config;
    config.edit_camera(std::nullopt, [](CameraConfig& camera) { camera.next_flip_h = true; });
    REQUIRE(before.face_camera);
    CHECK_FALSE(before.face_camera->next_flip_h);
    const Json saved = to_json(config);
    CHECK(saved["settings"]["gui_face_tracking"] == true);
    CHECK(saved["face_camera"]["capture_source"] == 0);
    CHECK(saved["face_camera"]["next_flip_h"] == true);
    CHECK_FALSE(saved["face_camera"].contains("calibration_points"));
    CHECK(to_json(config_from_json(saved)) == saved);
}

TEST_CASE("one invalid field keeps the rest and a copy of the file") {
    TempDir dir;
    Json data = to_json(Config{});
    data["settings"]["gui_osc_port"] = "not a port";
    data["settings"]["gui_language"] = "ja";
    data["left_eye"]["next_crop"] = {1, 2};
    data["right_eye"] = 7;
    ConfigStore store(dir.path);
    paths::atomic_write(store.file(), data.dump());
    store.load();
    const auto config = store.get();
    CHECK(config->settings.gui_osc_port == 9000);
    CHECK(config->settings.gui_language == "ja");
    CHECK_FALSE(config->left_eye.next_crop);
    CHECK(fs::exists(dir.path / "eyetrack_settings.corrupt"));
}

TEST_CASE("a broken file falls back to the backup, and never replaces it") {
    TempDir dir;
    ConfigStore store(dir.path);
    store.edit([](Config& c) { c.settings.gui_osc_port = 9100; }, true);
    store.edit([](Config& c) { c.settings.gui_osc_port = 9200; }, true);
    paths::atomic_write(store.file(), "{broken");
    ConfigStore again(dir.path);
    again.load();
    CHECK(again.get()->settings.gui_osc_port == 9100);
    again.save();
    CHECK(Json::parse(paths::read_file(again.backup_file()))["settings"]["gui_osc_port"] == 9100);
}

TEST_CASE("a folder that cannot be written costs only the file") {
    TempDir dir;
    ConfigStore store(dir.path / "missing");
    store.edit([](Config& c) { c.settings.gui_osc_port = 9100; });
    CHECK_FALSE(store.save());
    CHECK(store.get()->settings.gui_osc_port == 9100);
    CHECK_FALSE(fs::exists(store.file()));
}

TEST_CASE("files written by the Python app load, NaN included") {
    TempDir dir;
    ConfigStore store(dir.path);
    paths::atomic_write(store.file(), R"({"version": 9, "left_eye": {"calib_XOFF": NaN, "capture_source": "NaN://x"}, "settings": {"gui_osc_port": 9005}})");
    store.load();
    CHECK(store.get()->settings.gui_osc_port == 9005);
    CHECK_FALSE(store.get()->left_eye.calib_XOFF);
    CHECK(source_text(store.get()->left_eye.capture_source) == "NaN://x");
}

TEST_CASE("migrations") {
    const auto migrate = [](Json settings, int version) {
        return migrate_config({{"version", version}, {"settings", std::move(settings)}})["settings"];
    };
    CHECK(migrate({{"gui_NEXT_BSB", true}, {"gui_NEXT", false}}, 3) == Json{{"gui_NEXT_BSB", false}, {"gui_NEXT", true}});
    CHECK(migrate({{"gui_model_variant", "tobii large"}}, 5) == Json{{"gui_model_variant", "PSVR"}, {"gui_model_size", "LARGE"}});
    CHECK(migrate({{"gui_osc_oscquery", false}}, 6)["gui_osc_oscquery"] == true);
    CHECK(migrate({{"gui_osc_oscquery", false}}, 7)["gui_osc_oscquery"] == false);
    CHECK(migrate({{"gui_HSF", true}}, 7)["gui_AHRAC"] == true);
    CHECK_FALSE(migrate({{"gui_HSF", true}, {"gui_LEAP", true}}, 7).contains("gui_AHRAC"));
    CHECK(migrate({{"gui_NEXT_lid_sync", 50}}, 8)["gui_NEXT_lid_sync"] == kDefaultSync);
    const Json eye = migrate_config({{"version", 2},
                                     {"left_eye", {{"calib_axes", {1, 2}}, {"calib_evecs", {{1, 0}}}, {"calib_XOFF", 1}}},
                                     {"settings", {{"gui_NEXT_calibration", true}}}});
    CHECK(eye["left_eye"]["next_classic_calibration_active"] == true);
    CHECK_FALSE(eye["settings"].contains("gui_NEXT_calibration"));
}

TEST_CASE("a Python tracker or no tracker opens with NEXT, including after a save") {
    const char* names[] = {"gui_DADDY", "gui_AHRAC", "gui_RANSAC3D"};
    for (unsigned mask = 0; mask < 8; ++mask) {
        CAPTURE(mask);
        TempDir dir;
        ConfigStore store(dir.path);
        Json settings = {{"gui_NEXT", false}, {"gui_LEAP", false}, {"gui_NEXT_lid", true}, {"gui_pupil_dilation", true},
                         {"gui_thresh_add", 39}, {"gui_AHRACP", 4}, {"gui_DADDYP", 2}, {"gui_RANSAC3DP", 1}, {"gui_LEAPP", 3},
                         {"ibo_average_output_samples", 7}, {"future_option", {{"value", 4}}}};
        for (unsigned i = 0; i < 3; ++i) settings[names[i]] = (mask & (1u << i)) != 0;
        const Json camera = {{"focal_length", 77}, {"calibration_points_3d", {{0.5, 1.0, nullptr}}}};
        paths::atomic_write(store.file(), Json{{"version", 9}, {"settings", settings}, {"left_eye", camera}}.dump());
        store.load();
        const auto check_next = [&] {
            const auto config = store.get();
            CHECK(config->settings.gui_NEXT);
            CHECK_FALSE(config->settings.gui_LEAP);
            CHECK(tracker_name(config->settings) == "NEXT");
            const Json active = settings_to_json(config->settings);
            for (const char* key : {"gui_DADDY", "gui_AHRAC", "gui_RANSAC3D", "gui_NEXT_lid", "gui_pupil_dilation", "gui_thresh_add",
                                    "future_option"})
                CHECK_FALSE(active.contains(key));
        };
        check_next();
        store.update({{"gui_language", "ja"}}, true);
        const Json saved = Json::parse(paths::read_file(store.file()));
        if (!mask) settings["gui_NEXT"] = true;
        for (const auto& [key, value] : settings.items()) CHECK(saved["settings"].at(key) == value);
        for (const auto& [key, value] : camera.items()) CHECK(saved["left_eye"].at(key) == value);
        store.load();
        check_next();
        CHECK(store.get()->settings.gui_language == "ja");

        store.update({{"gui_NEXT", false}, {"gui_LEAP", true}}, true);
        store.load();
        CHECK(tracker_name(store.get()->settings) == "LEAP");
        const Json leap = Json::parse(paths::read_file(store.file())).at("settings");
        CHECK(leap.at("gui_LEAP") == true);
        CHECK(leap.at("gui_NEXT") == false);
        for (const char* key : names) CHECK_FALSE(leap.value(key, false));
        CHECK(leap.at("gui_thresh_add") == 39);
        CHECK(leap.at("gui_pupil_dilation") == true);
    }
}

TEST_CASE("supported trackers take priority in older and hand-edited files") {
    const auto selected = [](Json settings, int version = 9) {
        return config_from_json(migrate_config({{"version", version}, {"settings", std::move(settings)}})).settings;
    };
    CHECK(selected(Json::object()).gui_NEXT);
    CHECK(selected({{"gui_NEXT", false}, {"gui_HSF", true}}, 7).gui_NEXT);
    CHECK(selected({{"gui_NEXT", false}, {"gui_DADDY", true}}, 8).gui_NEXT);
    CHECK(selected({{"gui_LEAP", true}}).gui_LEAP);
    CHECK(selected({{"gui_NEXT", false}, {"gui_LEAP", true}, {"gui_AHRAC", true}}).gui_LEAP);
    const Settings both = selected({{"gui_NEXT", true}, {"gui_LEAP", true}, {"gui_RANSAC3D", true}});
    CHECK(both.gui_NEXT);
    CHECK_FALSE(both.gui_LEAP);
    const Settings stereo = selected({{"gui_NEXT", false}, {"gui_LEAP", true}, {"gui_NEXT_BSB", true}});
    CHECK(stereo.gui_NEXT);
    CHECK_FALSE(stereo.gui_LEAP);
    CHECK_FALSE(stereo.gui_NEXT_BSB);
}

TEST_CASE("the old shared lid threshold feeds both eyes") {
    const Config config = config_from_json({{"settings", {{"leap_lid_close_threshold", 0.3}, {"leap_lid_close_threshold_right", 0.2}}}});
    CHECK(config.settings.leap_lid_close_threshold_left == 0.3);
    CHECK(config.settings.leap_lid_close_threshold_right == 0.2);
}

TEST_CASE("a typed camera address is stored as the camera needs it") {
    CHECK(parse_source(" 0 ") == CaptureSource(0));
    CHECK(parse_source("") == CaptureSource());
    CHECK(source_text(parse_source("192.168.1.5")) == "http://192.168.1.5/");
    CHECK(source_text(parse_source("cam.local/stream")) == "http://cam.local/stream");
    CHECK(source_text(parse_source("COM12345")) == "COM12345");
    CHECK(source_text(parse_source("video.mp4")) == "video.mp4");
}

TEST_CASE("concurrent edits are all kept and every save is valid JSON") {
    TempDir dir;
    ConfigStore store(dir.path);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&] {
            for (int i = 0; i < 10; ++i) store.edit([](Config& c) { ++c.settings.gui_osc_port; }, true);
        });
    for (auto& thread : threads) thread.join();
    CHECK(store.get()->settings.gui_osc_port == 9040);
    CHECK(Json::parse(paths::read_file(store.file()))["settings"]["gui_osc_port"] == 9040);
}

TEST_CASE("a V1 output saved before pyVRCFT stays selected across a save") {
    const Config loaded = config_from_json({{"settings", {{"gui_osc_vrcft_v1", true}, {"gui_use_module", true}}}});
    CHECK_FALSE(loaded.settings.gui_pyvrcft);
    const Config again = config_from_json(to_json(loaded));
    CHECK(again.settings.gui_osc_vrcft_v1);
    CHECK(again.settings.gui_use_module);
    CHECK_FALSE(again.settings.gui_pyvrcft);
    CHECK_FALSE(again.settings.gui_osc_vrcft_v2);
}

TEST_CASE("an output from before pyVRCFT sends to its own place, whatever the old module option says") {
    const auto load = [](const char* output, bool module) {
        return config_from_json({{"settings", {{output, true}, {"gui_use_module", module}}}}).settings;
    };
    CHECK(load("gui_osc_vrcft_v2", false).gui_use_module);
    CHECK_FALSE(load("gui_vrc_native", true).gui_use_module);
    CHECK_FALSE(load("gui_osc_vrcft_v1", false).gui_use_module);  // V1 can go straight to VRChat
}

TEST_CASE("retired drift and module settings survive edits only in the shared file") {
    TempDir dir;
    const Json retired{{"gui_outer_side_falloff", true}, {"gui_right_eye_dominant", true}, {"gui_left_eye_dominant", true},
                       {"gui_eye_dominant_diff_thresh", 0.05}, {"gui_OutputMultiplier", 1.25},
                       {"gui_WidenThresholdV1_min", 0.1}, {"gui_WidenThresholdV1_max", 0.8},
                       {"gui_WidenThresholdV2_min", 0.2}, {"gui_WidenThresholdV2_max", 1.2},
                       {"gui_SqueezeThresholdV1_min", 0.3}, {"gui_SqueezeThresholdV1_max", 0.4},
                       {"gui_SqueezeThresholdV2_min", 0.2}, {"gui_SqueezeThresholdV2_max", -0.7},
                       {"gui_EyebrowThresholdRising", 0.75}, {"gui_EyebrowThresholdLowering", 0.12}};
    Json data = to_json(Config{});
    data["settings"].update(retired);
    data["settings"]["gui_osc_recenter_address"] = "/custom/center";
    data["settings"]["gui_osc_recalibrate_address"] = "/custom/calibrate";
    data["settings"]["gui_use_gpu"] = false;
    data["settings"]["gui_tracking_device"] = "gpu";
    ConfigStore store(dir.path);
    store.edit([&](Config& c) { c = config_from_json(data); }, true);
    store.update({{"gui_NEXT", false}, {"gui_LEAP", true}}, true);
    ConfigStore again(dir.path);
    again.load();
    const auto config = again.get();
    const Json active = settings_to_json(config->settings);
    const Json saved = to_json(*config);
    for (const auto& [key, value] : retired.items()) {
        CHECK_FALSE(active.contains(key));
        CHECK(saved["settings"].at(key) == value);
    }
    CHECK(config->settings.gui_osc_recenter_address == "/custom/center");
    CHECK(config->settings.gui_osc_recalibrate_address == "/custom/calibrate");
    CHECK_FALSE(config->settings.gui_use_gpu);
    CHECK(config->settings.gui_tracking_device == "gpu");
}
