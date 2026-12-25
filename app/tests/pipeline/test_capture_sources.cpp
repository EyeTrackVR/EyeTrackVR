// The camera sources the user can pick, and "run in background"
#include <atomic>

#include "camera/frame_eye.hpp"
#include "camera/psvr2_toolkit.hpp"
#include "core/clock.hpp"
#include "core/sync.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "pipeline/background_mode.hpp"
#include "pipeline/capture_sources.hpp"

using namespace etvr;

namespace {

FoundSource found(std::string label, std::string value = "") {
    if (value.empty()) value = label;
    return {label, value, source_kind(value)};
}

const std::string kLeftTracker = "http://ETVR-Left.local/", kRightTracker = "http://ETVR-Right.local/";
const FoundSource kWebcam = found("Integrated Webcam", "uvc:Integrated Webcam@a");

}  // namespace

TEST_CASE("a source field becomes the source to store") {
    const SourceMap labels{{"USB Camera", "uvc:USB Camera@x"}, {"Tracker (COM5)", "COM5"}};
    const std::pair<const char*, CaptureSource> cases[] = {
        {"", {}},
        {"  ", {}},
        {" 0 ", 0},
        {"12", 12},
        {"USB Camera", "uvc:USB Camera@x"},
        {" Tracker (COM5) ", "COM5"},
        {"COM12345", "COM12345"},
        {"/dev/ttyUSB0", "/dev/ttyUSB0"},
        {"uvc:Cam@addr", "uvc:Cam@addr"},
        {"hmd://left", "hmd://left"},
        {"eye.MP4", "eye.MP4"},
        {"abc", "abc"},
        {"192.168.1.20", "http://192.168.1.20/"},
        {"99999999999999", "http://99999999999999/"},
    };
    for (const auto& [typed, want] : cases) {
        CAPTURE(typed);
        CAPTURE(source_text(normalize_camera_input(typed, labels)));
        CHECK(normalize_camera_input(typed, labels) == want);
    }
}

TEST_CASE("the source list numbers equal webcams and keeps the old ones while it looks for new ones") {
    const SourceMap psvr2{{"PSVR2", "psvr2://"}};
    ScanResults results;
    results.network = {"hmd://left", kLeftTracker};
    const SourceMap before{{"Old Cam", "uvc:Old Cam@o"}, {"COM3", "COM3"}};
    SourceList list = build_source_list(results, before, psvr2);
    CHECK(list.choices == std::vector<std::string>{"hmd://left", kLeftTracker, "Old Cam"});
    CHECK_FALSE(list.map.source_of("COM3"));  // gone, until its search finds it again

    results.uvc = {{0, "Cam", "a"}, {1, "Other", "b"}, {2, "Cam", "c"}};
    results.serial = {{"Other", "COM7"}, {"USB Serial (COM5)", "COM5"}};
    CHECK(results.complete());
    list = build_source_list(results, before, psvr2);
    CHECK(list.choices ==
          std::vector<std::string>{"hmd://left", kLeftTracker, "Other [serial]", "USB Serial (COM5)", "Cam (1)", "Other", "Cam (2)"});
    const auto source = [&](const char* label) {
        const std::string* value = list.map.source_of(label);
        return value ? *value : "";
    };
    CHECK(source("Cam (1)") == "uvc:Cam@a");
    CHECK(source("Cam (2)") == "uvc:Cam@c");
    CHECK(source("Other") == "uvc:Other@b");
    CHECK(source("Other [serial]") == "COM7");
    CHECK(source("PSVR2") == "psvr2://");  // known, but the page offers it by itself
}

// ---- The scan

TEST_CASE("a scan reports each search as it ends, and a failed one as nothing found") {
    Event release;
    ScanSearches searches;
    searches.uvc = [&] {
        release.wait_for(10);
        return std::vector<UvcCamera>{{0, "Cam", "a"}};
    };
    searches.network = []() -> std::vector<std::string> { throw std::runtime_error("no network"); };
    std::vector<CaptureSource> skipped;
    searches.serial = [&](const std::vector<CaptureSource>& skip) {
        skipped = skip;
        return std::vector<std::pair<std::string, std::string>>{{"Tracker", "COM5"}};
    };
    SourceScanner scanner(searches);
    std::vector<ScanResults> updates;
    scanner.start({std::string("COM9")}, [&](const ScanResults& found, bool superseded) {
        CHECK_FALSE(superseded);
        updates.push_back(found);
    });
    const auto wait_for = [&](std::size_t count) {
        for (const double end = now_s() + 10; updates.size() < count && now_s() < end; sleep_s(0.001)) ui_thread::drain();
        REQUIRE(updates.size() == count);
    };
    wait_for(2);
    CHECK((updates[1].network && updates[1].network->empty()));
    CHECK((updates[1].serial && updates[1].serial->size() == 1));
    CHECK_FALSE(updates[1].uvc);
    CHECK(skipped == std::vector<CaptureSource>{std::string("COM9")});
    release.set();
    wait_for(3);
    CHECK((updates[2].complete() && updates[2].uvc->size() == 1));
}

TEST_CASE("an older scan is marked as such, and none reports after the scanner is gone") {
    std::atomic<int> calls = 0;
    Event release;
    ScanSearches searches;
    searches.uvc = [&] {
        if (calls++ == 0) release.wait_for(10);
        return std::vector<UvcCamera>{};
    };
    searches.network = [] { return std::vector<std::string>{}; };
    searches.serial = [](const auto&) { return std::vector<std::pair<std::string, std::string>>{}; };
    int updates = 0;
    std::vector<bool> ended;  // superseded, per finished scan
    {
        SourceScanner scanner(searches);
        const auto count = [&](const ScanResults& found, bool superseded) {
            ++updates;
            if (found.complete()) ended.push_back(superseded);
        };
        const auto drain_until = [&](std::size_t scans) {
            for (const double end = now_s() + 10; ended.size() < scans && now_s() < end; sleep_s(0.001)) ui_thread::drain();
        };
        scanner.start({}, count);
        while (calls == 0) sleep_s(0.001);
        scanner.start({}, count);
        drain_until(1);
        release.set();
        drain_until(2);
        CHECK(ended == std::vector{false, true});
        updates = 0;
        scanner.start({}, count);
    }
    ui_thread::drain();
    CHECK(updates == 0);
}

// ---- Which source is which eye

TEST_CASE("the kind of a source, and the order the wizard lists them in") {
    const std::pair<const char*, SourceKind> cases[] = {
        {"uvc:USB Camera@\\\\?\\usb#1", SourceKind::Uvc}, {"0", SourceKind::Uvc},
        {"COM5", SourceKind::Serial},                     {"/dev/ttyUSB0", SourceKind::Serial},
        {"http://ETVR-Left.local/", SourceKind::Network}, {kFrameLeftSource, SourceKind::Frame},
        {psvr2::kSource, SourceKind::Psvr2},              {"clip.mp4", SourceKind::Other},
    };
    for (const auto& [value, kind] : cases) {
        CAPTURE(value);
        CHECK(source_kind(value) == kind);
    }
    const auto sources = sources_from_scan(
        {{"Integrated Webcam", "uvc:Integrated Webcam@a"}, {"USB Serial (COM5)", "COM5"}, {kLeftTracker, kLeftTracker}, {"", "ignored"}});
    CHECK(sources == std::vector{found(kLeftTracker), found("USB Serial (COM5)", "COM5"), kWebcam});
}

TEST_CASE("a side is only read from a word of its own") {
    CHECK(side_hint(found(kLeftTracker)) == EyeId::Left);
    CHECK(side_hint(found("Tracker RIGHT", "COM5")) == EyeId::Right);
    for (const char* label : {"Bright Camera", "Left Right Cam", "USB Camera"}) CHECK_FALSE(side_hint(found(label)));
}

TEST_CASE("a stored source has a short name") {
    CHECK(source_label(std::string("uvc:USB Camera@\\\\?\\usb#1")) == "USB Camera");
    CHECK(source_label(std::string(psvr2::kSource)) == psvr2::kLabel);
    CHECK(source_label(std::string("COM5")) == "COM5");
    CHECK(source_label(0) == "0");
}

TEST_CASE("the wizard's proposal of which camera is which eye") {
    const FoundSource left = found(kLeftTracker), right = found(kRightTracker);
    const FoundSource bigeye = found("Bigscreen Bigeye", "uvc:Bigscreen Bigeye@b"), usb = found("USB Camera", "uvc:USB Camera@a");
    const FoundSource com3 = found("USB (COM3)", "COM3"), com4 = found("USB (COM4)", "COM4"), com5_left = found("Left (COM5)", "COM5");
    const FoundSource toolkit = found(psvr2::kLabel, psvr2::kSource);
    struct Case {
        const char* headset;
        std::vector<FoundSource> sources;
        Assignment want;
    };
    const Case cases[] = {
        {"frame", {}, {kFrameLeftSource, kFrameRightSource, true}},
        // One camera for both eyes: a lone unknown one is a guess
        {"bigscreen", {kWebcam, bigeye}, {bigeye.value, bigeye.value, true}},
        {"bigscreen", {usb}, {usb.value, usb.value, false}},
        {"bigscreen", {kWebcam, usb}, {}},
        {"psvr", {usb, toolkit}, {psvr2::kSource, psvr2::kSource, true}},
        {"psvr", {usb}, {usb.value, usb.value, false}},
        // Named trackers are certain, whatever the order and the other webcams
        {"etvr", {right, kWebcam, left}, {kLeftTracker, kRightTracker, true}},
        {"etvr", {com3, com4, kWebcam}, {"COM3", "COM4", false}},
        {"etvr", {com3, com5_left}, {"COM5", "COM3", false}},
        {"etvr", {right}, {"", kRightTracker, true}},
        {"etvr", {kWebcam}, {kWebcam.value, "", false}},
        {"etvr", {kWebcam, usb, bigeye}, {}},
        {"etvr", {}, {}},
    };
    int number = 0;
    for (const Case& c : cases) {
        const Assignment got = proposed_assignment(c.headset, c.sources);
        INFO("case " << number++ << ": " << got.left << " | " << got.right << " | " << got.sure);
        CHECK(got == c.want);
    }
}

TEST_CASE("only a new user gets the setup wizard") {
    struct Case {
        CaptureSource left, right;
        bool done;
        FirstRun want;
    };
    const Case cases[] = {
        {{}, {}, false, FirstRun::Open},
        {std::string(" "), std::string(), false, FirstRun::Open},
        {0, {}, false, FirstRun::MarkDone},  // index 0 is a camera
        {{}, std::string("COM5"), false, FirstRun::MarkDone},
        {{}, {}, true, FirstRun::None},
    };
    for (const Case& c : cases) {
        Config config;
        config.left_eye.capture_source = c.left;
        config.right_eye.capture_source = c.right;
        config.settings.gui_setup_wizard_done = c.done;
        CHECK(first_run_action(config) == c.want);
    }
}

// ---- Run in background

TEST_CASE("in the background tracking runs with a game or the window, and a while after") {
    SUBCASE("off: always") {
        TrackingGate gate(10);
        CHECK(gate.update(false, false, false, 0));
        CHECK(gate.update(false, false, false, 1000));
        CHECK(gate.update(true, false, false, 1003));  // turned on: the grace period starts
        CHECK_FALSE(gate.update(true, false, false, 1010));
    }
    SUBCASE("started hidden") {
        TrackingGate gate(10);
        CHECK_FALSE(gate.update(true, false, false, 0));
        CHECK_FALSE(gate.update(true, false, false, 500));
        CHECK(gate.update(true, false, true, 501));
        CHECK(gate.update(true, false, false, 510.9));  // SteamVR Home between two games
        CHECK_FALSE(gate.update(true, false, false, 511));
        CHECK(gate.update(true, true, false, 600));
        CHECK_FALSE(gate.update(true, false, false, 610));
    }
}

TEST_CASE("the app only starts hidden at sign-in, when asked to and set up") {
    Settings settings;
    settings.gui_background_mode = settings.gui_setup_wizard_done = true;
    CHECK(start_hidden(true, settings));
    CHECK_FALSE(start_hidden(false, settings));
    settings.gui_setup_wizard_done = false;
    CHECK_FALSE(start_hidden(true, settings));
    settings.gui_setup_wizard_done = true;
    settings.gui_background_mode = false;
    CHECK_FALSE(start_hidden(true, settings));
}
