#include <nlohmann/json.hpp>

#include "calibration/next_refine_overlay.hpp"

#include "core/calibration_state.hpp"
#include "core/i18n.hpp"
#include "doctest.h"
#include "platform/sound.hpp"
#include "platform/tts.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"

using namespace etvr;
using namespace etvr::test;

namespace {

struct Bench : RunEnv {
    Headset headset;
    calibration_state::OverlayRunGuard run{calibration_state::OverlayRun::Refine};
    std::vector<std::string> spoken;

    Bench() {
        tts::set_speech_hook([this](const std::string& text, const std::string&, const std::string&) { spoken.push_back(text); });
    }
    ~Bench() { tts::set_speech_hook({}); }
    size_t count(const std::string& start) const {
        size_t found = 0;
        for (const std::string& line : headset.commands) found += line.starts_with(start);
        return found;
    }
};

}  // namespace

TEST_CASE("the capture run speaks every prompt once and keeps one beat") {
    Bench bench;
    std::vector<std::pair<double, std::string>> spoken, sounds;
    set_sound_hook([&](const std::filesystem::path& file) { sounds.emplace_back(bench.headset.now, file.filename().string()); });
    const PromptSpeaker speak = [&](std::string_view key) {
        const double started = bench.headset.now;
        spoken.emplace_back(started, key);
        return SpokenPrompt{[&bench, started] { return bench.headset.now - started >= 3.0; }, 3.0};
    };
    refinement::ExpressionCaptureController controller(refinement::expression_steps());
    const RunTools tools = bench.headset.tools();
    const auto overlay = tools.launch({"interactive"}, 120.0);
    run_expression_capture(*overlay, controller, tools, speak);

    REQUIRE(spoken.size() == 3);
    CHECK(spoken[0].second == "refine.intro");
    CHECK(spoken[1].second == "refine.neutral");
    CHECK(spoken[2].second == "refine.closed");
    CHECK(bench.count("50 ") == 3);
    CHECK(bench.count("111 ") == refinement::expression_steps().size());
    CHECK(bench.headset.commands[1] == "110");
    CHECK(bench.headset.commands.back() == "119");

    // One frame every 10 ms tells when each step was captured
    std::vector<refinement::PassRecord> passes;
    for (double t = 100.0; t < bench.headset.now; t += 0.01) {
        passes.emplace_back();
        passes.back().t = t;
    }
    const auto frames = controller.step_frames(passes);
    const auto& closed = frames.at(refinement::kStepClosed);
    CHECK(closed.front().t == doctest::Approx(spoken[2].first + 3.0 + 0.5 + 1.5).epsilon(0.002));
    CHECK(closed.back().t - closed.front().t == doctest::Approx(1.5).epsilon(0.08));
    // The chime says that the eyes may open again
    REQUIRE(sounds.size() == 1);
    CHECK(sounds[0].second == "completed.wav");
    CHECK(sounds[0].first >= closed.back().t);
    CHECK(sounds[0].first < closed.back().t + 0.11);
}

TEST_CASE("a prompt that could not be spoken stays up for as long as it takes to read") {
    Bench bench;
    const RunTools tools = bench.headset.tools();
    const auto overlay = tools.launch({"interactive"}, 120.0);
    const double started = bench.headset.now;
    wait_spoken(*overlay, {[] { return true; }, 4.0}, tools);
    CHECK(bench.headset.now - started == doctest::Approx(4.5).epsilon(0.01));
    // Nor does a voice that never ends hold up the run
    const double again = bench.headset.now;
    wait_spoken(*overlay, {[] { return false; }, 4.0}, tools);
    CHECK(bench.headset.now - again == doctest::Approx(15.5).epsilon(0.01));
}

TEST_CASE("the lines of a prompt are spoken as sentences") {
    CHECK(prompt_sentences("Close your eyes gently\nOpen them at the chime.") == "Close your eyes gently. Open them at the chime.");
    CHECK(prompt_sentences(" One, \r\n\n two!\n") == "One, two!");
    CHECK(prompt_sentences("\xE7\x9B\xAE\xE3\x80\x82\n\xE7\x9B\xAE") == "\xE7\x9B\xAE\xE3\x80\x82 \xE7\x9B\xAE.");
    CHECK(prompt_sentences("").empty());

    Bench bench;
    const SpokenPrompt prompt = speak_prompt("refine.closed");
    CHECK(bench.spoken == std::vector<std::string>{"Close your eyes gently. Open them at the chime."});
    CHECK(prompt.spoken());
    CHECK(prompt.reading_s == doctest::Approx(4.2));
}

TEST_CASE("a run stores what it learned about the relaxed and the closed face") {
    Bench bench;
    bool writable = true;
    SUBCASE("saved, and announced") {}
    SUBCASE("in use but not announced when the settings can't be written") {
        writable = false;
        bench.block_settings_file();
    }
    NextRefinement refinement("m.onnx", 8);
    bool closed = false;
    // The model runs while the user follows: a pass whenever the overlay is heard or told something
    const auto pass = [&](double now) {
        NextOutputs outputs;
        const float lid = closed ? 0.08f : 0.62f, x = 0.0f, y = 0.0f;
        outputs.values = {0.42f, lid, 0.0f, 0.58f, lid, 0.0f, x, y};
        refinement.process(outputs, 1.0, {true, true}, now);
    };
    RunTools tools = bench.headset.tools();
    const auto launch = tools.launch;
    int runs = 0;
    bench.headset.on_command = [&](const std::string& line) {
        if (line.starts_with("50 Close")) closed = true;
    };
    tools.keep_going = [&] {
        for (int i = 0; i < 5; ++i) pass(bench.headset.now);
        return true;
    };
    tools.launch = [&](const std::vector<std::string>& args, double timeout_s) {
        ++runs;
        return launch(args, timeout_s);
    };
    next_expression_refine_overlay(bench.config, refinement, true, tools);

    CHECK(runs == (writable ? 2 : 1));
    CHECK(bench.headset.launches[0] == std::vector<std::string>{"interactive"});
    CHECK(bench.headset.commands.back() == (writable ? "50 " + tr("refine.applied") : "200"));
    CHECK(bench.notices().empty());
    REQUIRE(bench.config.get()->settings.next_refine_expression);
    const auto stored = refinement::ExpressionRefinement::from_json(**bench.config.get()->settings.next_refine_expression);
    REQUIRE(stored.left);
    REQUIRE(stored.left->surface);
    CHECK(stored.left->surface->open_at({0.0, 0.0}) == doctest::Approx(0.62).epsilon(0.02));
    CHECK(stored.left->surface->closed < 0.2);
    CHECK(stored.left->brow_neutral.value() == doctest::Approx(0.42).epsilon(0.01));
    CHECK(std::filesystem::exists(bench.config.file()));
    CHECK(refinement.stop_recording().empty());

    reset_next_expression_refinement(bench.config);
    CHECK_FALSE(bench.config.get()->settings.next_refine_expression);
}

TEST_CASE("without usable frames the previous refinement stays and the user is told") {
    Bench bench;
    const JsonObject before(Json{{"kept", true}});
    bench.config.edit([&](Config& c) { c.settings.next_refine_expression = before; });
    NextRefinement refinement("m.onnx", 8);

    SUBCASE("nothing was recorded") {
        next_expression_refine_overlay(bench.config, refinement, true, bench.headset.tools());
        CHECK(bench.headset.commands.back() == "51 " + tr("refine.not_applied"));
        CHECK(bench.notices() == std::vector<std::string>{"refine.failed"});
    }
    SUBCASE("stopped") {
        bench.headset.on_command = [&](const std::string& line) {
            if (line.starts_with("111 ")) calibration_state::request_overlay_stop();
        };
        next_expression_refine_overlay(bench.config, refinement, true, bench.headset.tools());
        CHECK(bench.headset.commands.back() == "200");
        CHECK(bench.notices().empty());
        CHECK(bench.headset.launches.size() == 1);
    }
    SUBCASE("the overlay is not installed") {
        bench.headset.missing = true;
        next_expression_refine_overlay(bench.config, refinement, true, bench.headset.tools());
        CHECK(bench.notices() == std::vector<std::string>{kOverlayMissing});
    }
    CHECK(bench.config.get()->settings.next_refine_expression == before);
    CHECK_FALSE(std::filesystem::exists(bench.config.file()));
}
