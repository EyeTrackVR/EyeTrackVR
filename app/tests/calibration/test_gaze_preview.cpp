#include "calibration/gaze_preview.hpp"

#include <thread>

#include "doctest.h"
#include "fake_overlay.hpp"
#include "overlay_golden.hpp"
#include "run_env.hpp"
#include "scripted_overlay.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::test;
using Strings = std::vector<std::string>;

namespace {

EyeInfo info(double x, double y, double blink = 1.0) {
    EyeInfo out;
    out.x = x;
    out.y = y;
    out.blink = blink;
    return out;
}

}  // namespace

TEST_CASE("gaze packets are the ones Python sends") {
    Headset headset;
    ScriptedOverlay overlay(headset, 1.0);
    std::optional<GazePreviewStream> stream;
    std::optional<bool> inverted;
    for (const Json& step : overlay_golden()["preview"]) {
        if (inverted != step[0].get<bool>()) {
            inverted = step[0].get<bool>();
            Settings settings = golden_settings();
            settings.osc_invert_eye_close = *inverted;
            stream.emplace(settings, overlay, [&] { return headset.now.load(); });
        }
        headset.now = step[1].get<double>();
        headset.commands.clear();
        const double x = step[3].is_null() ? std::numeric_limits<double>::quiet_NaN() : step[3].get<double>();
        stream->feed(step[2] == "left" ? EyeId::Left : EyeId::Right, info(x, step[4], step[5]), step[6]);
        Strings expected;
        if (const Json& packet = step[7]; !packet.is_null()) {
            expected = {fmt::format("140 {:.4f} {:.4f} {:.4f}", packet[1].get<float>(), packet[2].get<float>(), packet[3].get<float>())};
        }
        CHECK(headset.commands == expected);
    }
}

TEST_CASE("an overlay that is gone is no error for the sender") {
    FakeOverlay fake;
    OverlaySession overlay({"preview"}, 60.0, fake.setup());
    overlay.close();
    GazePreviewStream stream(Settings{}, overlay);
    CHECK_NOTHROW(stream.feed(EyeId::Left, info(0.1, 0.1), true));
    CHECK_NOTHROW(stream.send_text("text"));
    CHECK_NOTHROW(stream.quit());
}

TEST_CASE("the preview shows the gaze until it is stopped") {
    RunEnv env;
    FakeOverlay fake;
    fake.preview = true;
    RunTools tools = RunTools::real();
    tools.launch = fake.launcher();
    GazePreview preview;
    preview.feed(EyeId::Left, info(0.1, 0.1), true);  // nothing is up yet
    std::thread run([&] { preview.run(env.config.get()->settings, true, tools); });
    CHECK(wait_until([&] {
        preview.feed(EyeId::Left, info(0.0, 0.0), true);
        return fake.commands().size() >= 2;
    }));
    preview.request_stop();
    run.join();
    const Strings commands = fake.commands();
    REQUIRE(commands.size() >= 3);
    CHECK(commands.front() == "50 Follow the dot with your eyes|The ring shows your gaze.");
    CHECK(commands[1] == "140 0.0000 0.0000 1.0000");
    CHECK(commands.back() == "200");
    CHECK(env.notices().empty());
    CHECK(fake.signal_port_free());
}

TEST_CASE("the preview ends when its overlay is closed, and says why when it never came up") {
    RunEnv env;
    FakeOverlay fake;
    fake.preview = true;
    fake.quit_after = 1;
    RunTools tools = RunTools::real();
    tools.launch = fake.launcher();
    GazePreview().run(env.config.get()->settings, true, tools);
    CHECK(env.notices().empty());

    Headset headset;
    headset.signals.clear();
    headset.exit_after_signals = 1;
    GazePreview().run(env.config.get()->settings, true, headset.tools());
    CHECK(env.notices() == Strings{"status.steamvr_not_running"});
    CHECK(headset.closed == 1);
}
