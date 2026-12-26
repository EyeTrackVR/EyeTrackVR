#include "calibration/next_smartcal.hpp"

#include <algorithm>
#include <cmath>
#include <random>
#include <set>

#include <nlohmann/json.hpp>

#include "core/calibration_state.hpp"
#include "core/i18n.hpp"
#include "core/paths.hpp"
#include "doctest.h"
#include "fake_overlay.hpp"
#include "platform/private_files.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;
using smartcal::Outcome;

namespace {

constexpr smartcal::OverlayGazeRange kRange{40.0, 15.0, -40.0, 0.0};  // of kFullRangeLine

// The model's raw gaze for an eye that looks at a dot
cv::Point2d model(cv::Point2d dot) {
    const cv::Point2d t = smartcal::dot_tangents(kRange, std::array{dot})[0];
    return {0.9 * t.x + 0.02, (t.y >= 0.0 ? 1.4 : 0.8) * t.y - 0.03};
}

// A headset, a user and the app's side of a run
struct Bench : RunEnv {
    Headset headset;
    calibration_state::OverlayRunGuard run{calibration_state::OverlayRun::Smartcal};
    std::vector<std::pair<double, cv::Point2d>> looks;  // since when, the raw gaze there
    double saccade_s = 0.0;
    double noise = 0.0;
    std::mt19937 random{7};
    int stop_at_dot = 0;

    Bench() {
        headset.on_command = [this](const std::string& line) {
            if (!line.starts_with("111 ")) return;
            looks.emplace_back(headset.now, model(headset.looks.back()));
            if (static_cast<int>(looks.size()) == stop_at_dot) calibration_state::request_overlay_stop();
        };
    }
    std::filesystem::path folder() const { return config.file().parent_path(); }

    smartcal::Sample gaze(double time) {
        for (auto look = looks.rbegin(); look != looks.rend(); ++look) {
            const auto& [since, raw] = *look;
            if (since > time) continue;
            cv::Point2d at = raw;
            if (time - since < saccade_s) at += static_cast<int>((time - since) / 0.02) % 2 ? cv::Point2d(0.1, -0.1) : cv::Point2d(-0.1, 0.1);
            if (noise > 0.0) {
                std::normal_distribution<double> normal(0.0, noise);
                at += {normal(random), normal(random)};
            }
            return {at.x, at.y, 0.7, 0.5};
        }
        return {0.0, 0.0, 0.7, 0.5};
    }
    ScriptedEye eye(EyeId id = EyeId::Left) {
        return {id, headset, [this](double time) { return gaze(time); }};
    }
    void calibrate(std::vector<CalibrationEye*> eyes, const std::shared_ptr<NextRefinement>& refinement = nullptr) {
        RunTools tools = headset.tools();
        tools.log_dir = folder();
        next_smartcal_overlay(eyes, config, refinement, true, tools);
    }
    std::vector<std::filesystem::path> recordings() const {
        std::vector<std::filesystem::path> files;
        std::error_code none;
        for (const auto& entry : std::filesystem::directory_iterator(folder() / "smartcal", none)) files.push_back(entry.path());
        return files;
    }
    Json recording() const {
        const auto files = recordings();
        REQUIRE(files.size() == 1);
        return Json::parse(paths::read_file(files[0]));
    }
    bool config_written() const { return std::filesystem::exists(config.file()); }
    const std::string& last_command() const { return headset.commands.back(); }
};

double off_deg(const smartcal::Transform& fit, cv::Point2d dot) {
    const cv::Point2d read = smartcal::apply(fit, model(dot)), truth = smartcal::dot_tangents(kRange, std::array{dot})[0];
    return std::hypot(std::atan(read.x) - std::atan(truth.x), std::atan(read.y) - std::atan(truth.y)) * 180.0 / 3.14159265358979;
}

std::vector<double> times(const Json& recording, const char* kind) {
    std::vector<double> out;
    for (const Json& event : recording["events"]) {
        if (event[1] == kind) out.push_back(event[0]);
    }
    return out;
}

}  // namespace

TEST_CASE("a run shows every dot, fits, tells the user and keeps a recording") {
    Bench bench;
    bench.saccade_s = 0.1;
    ScriptedEye eye = bench.eye();
    bench.config.edit([](Config& c) { c.settings.next_refine_gaze = "of an earlier calibration"; });
    // One without features, so that there is nothing to fit a refinement on
    const auto refinement = std::make_shared<NextRefinement>("m.onnx", std::nullopt);
    bench.calibrate({&eye}, refinement);

    REQUIRE(bench.headset.launches.size() == 2);
    CHECK(bench.headset.launches[0] ==
          std::vector<std::string>{"interactive", "--coverage=0.9", "--max-deg=30", "--max-deg-up=20", "--max-deg-down=28"});
    CHECK(bench.headset.launches[1][0] == "toast");
    const auto& commands = bench.headset.commands;
    CHECK(commands[0].starts_with("50 Look at the dot|"));
    // The centre dot comes up with the instruction, which goes away once the gaze rests on it
    CHECK(std::vector(commands.begin() + 1, commands.begin() + 4) == std::vector<std::string>{"110", "111 0.0000 0.0000", "98"});
    std::vector<std::string> shown;
    for (const cv::Point2d& dot : smartcal::default_dots()) shown.push_back(fmt::format("111 {:.4f} {:.4f}", dot.x, dot.y));
    CHECK(std::vector(commands.begin() + 4, commands.end() - 3) == std::vector(shown.begin() + 1, shown.end()));
    CHECK(std::vector(commands.end() - 3, commands.end()) == std::vector<std::string>{"119", "200", "50 Calibration set"});
    CHECK(bench.sounds() == std::vector<std::string>{"applied.wav"});
    CHECK(bench.headset.finished == 2);
    CHECK(bench.headset.closed == 2);
    CHECK_FALSE(eye.tracing);

    REQUIRE(eye.calibration.fit);
    for (const cv::Point2d dot : {cv::Point2d(0.6, 0.5), cv::Point2d(-0.4, -0.7)}) CHECK(off_deg(*eye.calibration.fit, dot) < 1e-3);
    CHECK(eye.calibration.lid_neutral == 0.7);
    CHECK(eye.calibration.brow_neutral == 0.5);
    CHECK(bench.config_written());
    CHECK_FALSE(bench.config.get()->settings.next_refine_gaze);

    const Json recording = bench.recording();
    CHECK(recording["format"] == 2);
    CHECK(recording["gaze_range"] == Json({40.0, 15.0, -40.0, 0.0}));
    CHECK(recording["capture_window_s"] == 0.45);
    REQUIRE(recording["layout"].size() == 18);
    CHECK(recording["layout"][2] == Json({-0.35, 0.35}));
    CHECK(recording["results"][0]["outcome"] == "applied");
    CHECK(recording["results"][0]["eye"] == "left");
    std::vector<std::string> kinds, wanted{"ready", "held", "capture", "captured"};
    for (const Json& event : recording["events"]) kinds.push_back(event[1]);
    for (int dot = 1; dot < 18; ++dot) wanted.insert(wanted.end(), {"show", "held", "capture", "captured"});
    wanted.push_back("end");
    CHECK(kinds == wanted);
    CHECK(recording["events"][0][2] == true);
    CHECK(recording["events"].back()[2] == nullptr);

    // Every dot stays up equally long, and the recording gives the same fit again
    const auto held = times(recording, "held"), show = times(recording, "show");
    for (size_t i = 0; i < show.size(); ++i) CHECK(show[i] - held[i] == doctest::Approx(0.8).epsilon(0.02));
    const auto start = times(recording, "capture"), end = times(recording, "captured");
    smartcal::EyeCapture capture;
    for (const Json& frame : recording["eyes"]["left"]) {
        const double at = frame[0];
        CHECK(at <= times(recording, "end")[0]);
        for (size_t dot = 0; dot < start.size(); ++dot) {
            if (at < start[dot] || at > end[dot]) continue;
            capture.samples[static_cast<int>(dot)].push_back({frame[1], frame[2], frame[3], frame[4]});
            CHECK(cv::norm(cv::Point2d(frame[1], frame[2]) - model(smartcal::default_dots()[dot])) < 1e-5);
        }
    }
    CHECK(capture.samples.size() == 18);
    const auto again =
        smartcal::fit_eye(capture, std::nullopt, smartcal::dot_tangents(kRange, smartcal::default_dots()), smartcal::default_dots(), {});
    REQUIRE(again.fit);
    for (size_t i = 0; i < again.fit->w.size(); ++i) CHECK(std::abs(again.fit->w[i] - eye.calibration.fit->w[i]) < 1e-4);
}

TEST_CASE("a noisy camera still gets a fit, from the steadiest moment on each dot") {
    Bench bench;
    bench.noise = 0.045;
    ScriptedEye eye = bench.eye();
    bench.calibrate({&eye});
    const Json recording = bench.recording();
    std::set<int> unrested;
    for (const Json& event : recording["events"]) {
        if (event[1] == "unrested") unrested.insert(event[2].get<int>());
    }
    CHECK(unrested.size() > 9);
    CHECK(times(recording, "captured").size() == 18);
    const Json& result = recording["results"][0];
    CHECK(result["outcome"] == "applied");
    CHECK(result["dots_used"] >= 15);
    for (const int dot : result["unrested"]) CHECK(unrested.count(dot) == 1);
    REQUIRE(eye.calibration.fit);
    CHECK(off_deg(*eye.calibration.fit, {0.5, 0.5}) < 4.0);
}

TEST_CASE("the run's own passes give the next gaze refinement, and the one in effect does not bend the fit") {
    constexpr int kFeatures = 8;
    Bench bench;
    const auto refinement = std::make_shared<NextRefinement>("m.onnx", kFeatures);
    // A shared model whose gaze slips a little from frame to frame, with features that tell by how much
    std::normal_distribution<double> normal;
    std::vector<double> mix(3 * 2 * kFeatures);
    for (double& v : mix) v = normal(bench.random);
    const auto model_pass = [&](cv::Point2d raw, double time) {
        const double slip = normal(bench.random);
        NextOutputs outputs;
        const auto x = static_cast<float>(raw.x + 0.012 * slip), y = static_cast<float>(raw.y - 0.008 * slip);
        outputs.values = {0.5f, 0.7f, 0.0f, 0.5f, 0.7f, 0.0f, x, y};
        outputs.feat.create(2, kFeatures, CV_32F);
        for (int k = 0; k < 2 * kFeatures; ++k) {
            outputs.feat.ptr<float>()[k] = static_cast<float>(raw.x * mix[k] + raw.y * mix[2 * kFeatures + k] + slip * mix[4 * kFeatures + k]);
        }
        refinement->process(outputs, 1.0, {true, true}, time);
        return cv::Point2d(outputs.values[6], outputs.values[7]);
    };
    ScriptedEye eye(EyeId::Left, bench.headset, [&](double time) {
        const smartcal::Sample at = bench.gaze(time);
        const cv::Point2d raw = model_pass({at.x, at.y}, time);
        return smartcal::Sample{raw.x, raw.y, 0.7, 0.5};
    });
    const auto miss = [&] {
        const cv::Point2d target = model({0.3, -0.4});
        double sum = 0.0;
        for (int i = 0; i < 200; ++i) sum += cv::norm(model_pass(target, 0.0) - target);
        return sum / 200.0;
    };

    bench.calibrate({&eye}, refinement);
    REQUIRE(eye.calibration.fit);
    CHECK(off_deg(*eye.calibration.fit, {0.6, 0.5}) < 0.5);
    REQUIRE(bench.config.get()->settings.next_refine_gaze);
    CHECK(refinement->stop_recording().empty());
    const double before = miss();
    refinement->sync(bench.config.get()->settings);
    REQUIRE(refinement->gaze());
    CHECK(miss() < 0.5 * before);

    // The next run sees the model's own gaze, whatever the refinement in effect does to it
    auto bent = *refinement->gaze();
    for (auto& slot : bent.slots) {
        if (slot) slot->b += cv::Vec2d(1.0, 1.0);
    }
    refinement->set_gaze(std::make_shared<const refinement::GazeRefinement>(std::move(bent)));
    REQUIRE(miss() > 2.0 * before);
    bench.looks.clear();
    eye.calibration = {};
    bench.calibrate({&eye}, refinement);
    REQUIRE(eye.calibration.fit);
    CHECK(off_deg(*eye.calibration.fit, {0.6, 0.5}) < 0.5);
    CHECK(miss() > 2.0 * before);  // in effect again
}

TEST_CASE("a run against the overlay program, in real time") {
    RunEnv env;
    const calibration_state::OverlayRunGuard run{calibration_state::OverlayRun::Smartcal};
    private_files::TempDir logs{"etvr-smartcal-"};
    FakeOverlay fake;
    fake.interactive = true;
    fake.output = kFullRangeLine;
    const std::array<cv::Point2d, 6> layout{{{0, 0}, {-0.5, 0.6}, {0.5, 0.6}, {0.9, 0}, {0.5, -0.6}, {-0.5, -0.6}}};
    const auto raw_at = [](cv::Point2d dot) {
        const cv::Point2d t = smartcal::dot_tangents(kRange, std::array{dot})[0];
        return cv::Point2d{0.9 * t.x + 0.02, 0.8 * t.y - 0.03};
    };
    Headset clock;  // only tells the eye the time
    clock.now = now_s();
    RunTools tools = RunTools::real();
    tools.launch = fake.launcher();
    tools.supports = [](std::string_view) { return false; };
    tools.now = [&] {
        clock.now = now_s();
        return clock.now.load();
    };
    tools.log_dir = logs.path();
    // It looks where the program was last told to put the dot
    ScriptedEye eye(EyeId::Left, clock, [&](double) {
        cv::Point2d dot;
        for (const std::string& line : fake.commands()) {
            if (!line.starts_with("111 ")) continue;
            const size_t space = line.find(' ', 4);
            dot = {std::stod(line.substr(4)), std::stod(line.substr(space))};
        }
        const cv::Point2d raw = raw_at(dot);
        return smartcal::Sample{raw.x, raw.y, 0.7, 0.5};
    });
    const std::array<CalibrationEye*, 1> eyes{&eye};
    next_smartcal_overlay(eyes, env.config, nullptr, true, tools, layout);

    const auto commands = fake.commands();
    REQUIRE(commands.size() == 11);
    CHECK(commands[2] == "111 0.0000 0.0000");
    CHECK(commands[3] == "98");
    CHECK(commands[4] == "111 -0.5000 0.6000");
    CHECK(commands[9] == "119");
    CHECK(commands[10] == "200");
    CHECK(fake.signal_port_free());
    CHECK(env.notices().empty());
    CHECK(env.sounds() == std::vector<std::string>{"applied.wav"});
    REQUIRE(eye.calibration.fit);
    const cv::Point2d target = smartcal::dot_tangents(kRange, std::array{cv::Point2d(-0.7, 0.3)})[0];
    CHECK(cv::norm(smartcal::apply(*eye.calibration.fit, raw_at({-0.7, 0.3})) - target) < 1e-6);
}

TEST_CASE("a run that could set no gaze calibration says so without the success sound") {
    Bench bench;
    ScriptedEye eye(EyeId::Left, bench.headset, [](double) { return smartcal::Sample{0.0, 0.0, 0.7, 0.5}; });
    bench.calibrate({&eye});
    CHECK_FALSE(eye.calibration.fit);
    CHECK(bench.last_command() == "51 Calibration failed");
    CHECK(bench.sounds().empty());
    // The relaxed lids and brows are kept all the same
    CHECK(eye.calibration.lid_neutral == 0.7);
}

TEST_CASE("a stopped or failed run changes nothing") {
    const smartcal::Calibration before{smartcal::Transform{{0.7, 0.0, 0.0, 1.1, 0.0, 0.6}, {0.0, 0.01}, "angle"}, "norm", 0.6, 0.4};
    Bench bench;
    ScriptedEye eye = bench.eye();
    eye.calibration = before;

    SUBCASE("stopped by the user") {
        bench.stop_at_dot = 5;
        bench.calibrate({&eye});
        CHECK(bench.looks.size() == 5);
        CHECK(bench.last_command() == "200");
        CHECK(bench.recording()["results"].empty());
        CHECK(bench.notices().empty());
    }
    SUBCASE("the overlay does not say where the dots were") {
        bench.headset.log = "[INFO] Done";
        bench.calibrate({&eye});
        CHECK(bench.last_command() == "200");
        CHECK(bench.recording()["gaze_range"] == nullptr);
    }
    SUBCASE("SteamVR is not running") {
        bench.headset.signals.clear();
        bench.headset.exit_after_signals = 1;
        bench.calibrate({&eye});
        CHECK(bench.notices() == std::vector<std::string>{"status.steamvr_not_running"});
    }
    SUBCASE("the overlay is not installed") {
        bench.headset.missing = true;
        bench.calibrate({&eye});
        CHECK(bench.notices() == std::vector<std::string>{kOverlayMissing});
        CHECK(bench.recordings().empty());
    }
    CHECK(eye.calibration == before);
    CHECK_FALSE(eye.tracing);
    CHECK_FALSE(bench.config_written());
    CHECK(bench.headset.launches.size() == 1);
    CHECK(bench.sounds().empty());
}

TEST_CASE("a stop at any moment of a run leaves the old calibration or the finished new one") {
    const smartcal::Calibration before{smartcal::Transform{{0.7, 0.0, 0.0, 1.1, 0.0, 0.6}, {0.0, 0.01}, "angle"}, "norm", 0.6, 0.4};
    int checks = 0, kept = 0, replaced = 0;
    for (int stop_at = 1; stop_at == 1 || checks >= stop_at - 1; ++stop_at) {
        CAPTURE(stop_at);
        Bench bench;
        bench.config.edit([](Config& c) { c.settings.gui_NEXT_smartcal_recording = false; });
        ScriptedEye eye = bench.eye();
        eye.calibration = before;
        RunTools tools = bench.headset.tools();
        checks = 0;
        tools.keep_going = [&] { return ++checks < stop_at; };
        CalibrationEye* eyes[] = {&eye};
        next_smartcal_overlay(eyes, bench.config, nullptr, true, tools);
        const bool changed = !(eye.calibration == before);
        ++(changed ? replaced : kept);
        REQUIRE(bench.config_written() == changed);
        REQUIRE_FALSE(eye.tracing);
        REQUIRE(bench.notices().empty());
        REQUIRE(bench.headset.closed == static_cast<int>(bench.headset.launches.size()));
        REQUIRE((changed || (bench.last_command() == "200" && bench.sounds().empty())));
    }
    CHECK(kept > 100);
    CHECK(replaced > 0);
}

TEST_CASE("a fit whose settings can't be written is in use and in the recording all the same") {
    Bench bench;
    bench.block_settings_file();
    ScriptedEye eye = bench.eye();
    bench.calibrate({&eye});
    CHECK(eye.calibration.fit);
    CHECK(bench.recording()["results"][0]["outcome"] == "applied");
    CHECK(bench.sounds().empty());
}

TEST_CASE("in the per-eye gaze modes the dominant eye's fit serves both") {
    Bench bench;
    bench.config.edit([](Config& c) {
        c.settings.gui_NEXT_gaze_mode = "independent";
        c.settings.gui_NEXT_dominant_eye = "right";
        c.settings.gui_NEXT_calib_lids_brows = false;
        c.settings.gui_NEXT_smartcal_recording = false;
    });
    ScriptedEye left(EyeId::Left, bench.headset, [](double) { return smartcal::Sample{0.0, 0.0, 0.7, 0.5}; });
    ScriptedEye right = bench.eye(EyeId::Right);
    bench.calibrate({&left, &right});
    REQUIRE(right.calibration.fit);
    CHECK(left.calibration.fit == right.calibration.fit);
    CHECK_FALSE(right.calibration.lid_neutral);
    CHECK(bench.recordings().empty());
}

TEST_CASE("only the newest recordings are kept, and none without frames") {
    private_files::TempDir folder{"etvr-smartcal-"};
    for (int i = 0; i < 23; ++i) paths::atomic_write(folder.path() / fmt::format("20260101-0000{:02d}.json", i), "{}");
    SmartCalRecording recording;
    CHECK_FALSE(save_recording(recording, {}, folder.path()));
    recording.traces[EyeId::Left] = {};
    CHECK_FALSE(save_recording(recording, {}, folder.path()));
    recording.started = 1.0;
    recording.traces[EyeId::Left] = {{2.123456, {0.1234567, 0.2, 0.7, 0.5}}, {4.0, {}}};
    recording.events = {{3.0, "end", {}}};
    const auto path = save_recording(recording, {}, folder.path());
    REQUIRE(path);
    CHECK(Json::parse(paths::read_file(*path))["eyes"] == Json{{"left", Json::array({{1.1235, 0.12346, 0.2, 0.7, 0.5}})}});
    size_t files = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(folder.path())) ++files;
    CHECK(files == kRecordingsKept);
    CHECK_FALSE(std::filesystem::exists(folder.path() / "20260101-000003.json"));
    CHECK(std::filesystem::exists(folder.path() / "20260101-000004.json"));
}

TEST_CASE("the report is one line in every language") {
    smartcal::EyeResult failed, applied;
    failed.reason = "too_few_dots";
    applied.outcome = Outcome::AppliedBasic;
    i18n::init("en");
    CHECK(smartcal_headset_report(std::array{failed, applied}) == "Calibration set");
    CHECK(smartcal_headset_report(std::array{failed}) == "Calibration failed");
    CHECK(smartcal_log_report(std::array{applied}, true) == "Calibration set");
    CHECK(smartcal_log_report({}, true) == "Calibration stopped before it finished. Nothing was changed.");
    for (const i18n::Language& language : i18n::available_languages()) {
        CAPTURE(language.code);
        i18n::init(language.code);
        for (const auto& result : {failed, applied}) {
            const std::string text = smartcal_headset_report(std::array{result});
            CHECK_FALSE(text.empty());
            CHECK(text.find("smartcal.") == std::string::npos);
            CHECK(text.size() <= kHeadsetTextBytes);
        }
    }
    i18n::init("en");
}
