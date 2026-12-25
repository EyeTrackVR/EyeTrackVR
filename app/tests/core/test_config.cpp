#include <atomic>
#include <random>
#include <thread>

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
        c.settings.gui_dfr_games = {{"steam.app.1", {{"enabled", true}}}};
        c.settings.gui_language = "de";
        c.settings.gui_gpu_drawing = !c.settings.gui_gpu_drawing;
    }, true);
    ConfigStore again(dir.path);
    again.load();
    CHECK(to_json(*again.get()) == to_json(*store.get()));
    CHECK(has_source(again.get()->left_eye.capture_source));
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

TEST_CASE("one camera cannot feed both eyes, and an eye's listener hears only its own") {
    TempDir dir;
    ConfigStore store(dir.path);
    int left = 0, right = 0;
    store.add_listener([&](const Json&) { ++left; }, EyeId::Left);
    store.add_listener([&](const Json&) { ++right; }, EyeId::Right);
    CHECK(store.update_eye(EyeId::Left, {{"capture_source", 1}}));
    CHECK_FALSE(store.update_eye(EyeId::Right, {{"capture_source", "1"}}));
    CHECK(left == 1);
    CHECK(right == 0);
    store.update({{"gui_NEXT", false}});
    CHECK(left == 2);
    CHECK(right == 1);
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
