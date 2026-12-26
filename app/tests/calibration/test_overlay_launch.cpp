#include <fstream>
#include <system_error>
#include <utility>

#include "calibration/overlay_launch.hpp"
#include "core/clock.hpp"
#include "doctest.h"
#include "fake_overlay.hpp"
#include "overlay_golden.hpp"
#include "platform/os.hpp"
#include "run_env.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::test;
using Strings = std::vector<std::string>;

TEST_CASE("an overlay that finished is read to its last signal and may close by itself") {
    FakeOverlay fake;
    fake.signals = {0, 9};
    fake.linger_s = 0.4;
    OverlaySession overlay({"ellipse"}, 60.0, fake.setup());
    CHECK_FALSE(overlay.signalled());
    CHECK(overlay.recv({}) == 0);
    CHECK(overlay.signalled());
    CHECK(overlay.recv({}) == 9);
    overlay.finish();
    overlay.close();
    CHECK(overlay.exit_code() == 0);  // not ended by us
    CHECK(fake.printed().find("fake overlay started") != std::string::npos);
    CHECK(fake.signal_port_free());
    CHECK(overlay.signalled());
    CHECK(overlay.log_text().find("fake overlay started") != std::string::npos);
    CHECK_THROWS_AS(overlay.send(kCmdQuit, {}), OverlayError);
}

TEST_CASE("an overlay that quits early is noticed at once, with its exit code") {
    FakeOverlay fake;
    fake.exit_code = 7;
    const double started = now_s();
    OverlaySession overlay({"center"}, 60.0, fake.setup());
    CHECK_THROWS_WITH_AS(overlay.recv({}), "calibration overlay exited with code 7; see calibration-overlay.log", OverlayExited);
    CHECK_THROWS_AS(overlay.pause(10.0, {}), OverlayExited);
    CHECK(now_s() - started < 5.0);
}

TEST_CASE("the last signal of an overlay that has just ended is still read") {
    // Sends it and ends right when the session looks whether it still runs
    struct LastWord final : process::Child {
        net::Endpoint app;
        bool sent = false;
        int pid() const override { return 1; }
        std::optional<int> poll() override {
            if (!std::exchange(sent, true)) net::UdpSocket().send_to(app, std::string{0, 0, 0, 9});
            return 0;
        }
        std::optional<int> wait(double) override { return 0; }
        void terminate() override {}
        void kill() override {}
    };
    FakeOverlay fake;
    OverlaySetup setup = fake.setup();
    setup.signal_port = 0;
    const auto child = std::make_shared<LastWord>();
    setup.spawn = [&](const process::SpawnOptions&) { return child; };
    OverlaySession overlay({"ellipse"}, 60.0, setup);
    child->app = {net::kLoopback, overlay.signal_port()};
    CHECK(overlay.recv({}) == 9);
    CHECK_THROWS_AS(overlay.recv({}), OverlayExited);
}

TEST_CASE("the timeout counts from the last signal, and a silent overlay is ended") {
    FakeOverlay fake;
    fake.signals = {1, 2, 3, 4, 5, 6, 7, 8};
    fake.linger_s = 60.0;
    OverlaySession overlay({"finetune"}, 2.0, fake.setup());
    CHECK(overlay.recv({}) == 1);  // starting takes a moment; what counts comes after that
    const double started = now_s();
    for (int expected = 2; expected <= 8; ++expected) CHECK(overlay.recv({}) == expected);
    CHECK_FALSE(overlay.try_recv(0.0));
    CHECK_THROWS_AS(overlay.recv({}), OverlayTimeout);
    CHECK(now_s() - started > 2.1);
    CHECK_FALSE(overlay.exit_code());
    overlay.close();
    CHECK(overlay.exit_code());
    CHECK(fake.signal_port_free());
}

TEST_CASE("a stop ends a wait and a pause soon") {
    FakeOverlay fake;
    fake.linger_s = 60.0;
    OverlaySession overlay({"interactive"}, 60.0, fake.setup());
    double started = now_s();
    const KeepGoing briefly = [&] { return now_s() - started < 0.2; };
    CHECK_THROWS_AS(overlay.wait_for(kSigDotHeld, briefly), OverlayStopped);
    CHECK(now_s() - started < 1.0);
    started = now_s();
    CHECK_THROWS_AS(overlay.pause(5.0, briefly), OverlayStopped);
    CHECK(now_s() - started < 1.0);
}

TEST_CASE("the interactive mode gets its commands and answers them") {
    FakeOverlay fake;
    fake.interactive = true;
    OverlaySession overlay({"interactive"}, 10.0, fake.setup());
    overlay.wait_for(kSigReady);
    overlay.send_text(kCmdText, "Gr\xC3\xBC\xC3\x9F\nzwei");
    overlay.send(kCmdStartPass, {});
    overlay.wait_for(kSigPassRunning);
    overlay.send(kCmdDot, {-0.35f, 0.825f});
    overlay.wait_for(kSigDotHeld);
    overlay.send(kCmdEndPass, {});
    overlay.wait_for(kSigPassEnded);
    overlay.send(kCmdQuit, {});
    overlay.finish();
    overlay.close();
    CHECK(overlay.exit_code() == 0);
    CHECK(fake.commands() == Strings{"50 Gr\xC3\xBC\xC3\x9F|zwei", "110", "111 -0.3500 0.8250", "119", "200"});
}

TEST_CASE("a second session can't take the port, and leaves the first one alone") {
    FakeOverlay fake;
    fake.linger_s = 60.0;
    OverlaySession overlay({"ellipse"}, 60.0, fake.setup());
    CHECK_THROWS_AS(OverlaySession({"ellipse"}, 60.0, fake.setup()), OverlayError);
    CHECK_FALSE(overlay.exit_code());
}

TEST_CASE("a program that is not there is told apart from one that fails") {
    FakeOverlay fake;
    OverlaySetup setup = fake.setup();
    setup.command = [&](const Strings&) { return Strings{paths::to_utf8(fake.folder() / "missing")}; };
    CHECK_THROWS_AS(OverlaySession({"center"}, 1.0, setup), OverlayMissing);
    setup.command = [](const Strings&) -> Strings { throw OverlayMissing("not installed"); };
    CHECK_THROWS_AS(OverlaySession({"center"}, 1.0, setup), OverlayMissing);
    CHECK(fake.signal_port_free());
    setup = fake.setup();
    setup.spawn = [](const process::SpawnOptions&) -> std::shared_ptr<process::Child> {
        throw std::system_error(std::make_error_code(std::errc::executable_format_error));  // built for another system
    };
    CHECK_THROWS_AS(OverlaySession({"center"}, 1.0, setup), OverlayMissing);
    CHECK(fake.signal_port_free());
}

TEST_CASE("the app's exit ends a hung overlay within its budget") {
    FakeOverlay fake;
    fake.ignores_terminate = true;
    fake.linger_s = 60.0;
    OverlaySession overlay({"preview"}, 60.0, fake.setup());
    REQUIRE(wait_until([&] { return fake.printed().find("started") != std::string::npos; }));
    const double started = now_s();
    stop_live_overlays(0.5);
    CHECK(now_s() - started < 1.5);
    CHECK(wait_until([&] { return overlay.exit_code().has_value(); }));
    overlay.close();
    stop_live_overlays(0.5);  // nothing left
}

TEST_CASE("text is cut to what the overlay shows") {
    for (const Json& entry : overlay_golden()["headset_text"]) CHECK(headset_text(entry[0].get<Strings>()) == entry[1].get<std::string>());
}

TEST_CASE("a mode is only used when the program lists it, asked once per program") {
    const private_files::TempDir folder("etvr-modes-");
    const auto program = folder.path() / "EyeTrackVR-Overlay";
    std::ofstream(program) << "x";
    std::string usage = "EyeTrackVR-Overlay [9point|center|interactive|preview]\n    [--coverage=0.70]\n";
    std::vector<Strings> asked;
    const process::Runner run = [&](const Strings& args, const process::RunOptions& options) {
        CHECK(options.capture);
        asked.push_back(args);
        process::RunResult result;
        result.out = usage;
        return result;
    };
    CHECK(overlay_supports("interactive", program, run));
    CHECK_FALSE(overlay_supports("toast", program, run));
    CHECK(asked == std::vector<Strings>{{paths::to_utf8(program), "--help"}});
    // A newer program in its place is asked again
    usage = "EyeTrackVR-Overlay [9point|center|interactive|preview|toast]\n";
    std::filesystem::last_write_time(program, std::filesystem::last_write_time(program) + std::chrono::seconds(10));
    CHECK(overlay_supports("toast", program, run));
    CHECK(asked.size() == 2);

    CHECK_FALSE(overlay_supports("toast", folder.path() / "missing", run));
    std::filesystem::last_write_time(program, std::filesystem::last_write_time(program) + std::chrono::seconds(10));
    CHECK_FALSE(overlay_supports("toast", program, [](const Strings&, const process::RunOptions&) -> process::RunResult {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    }));
    CHECK(overlay_modes("EyeTrackVR-Overlay [--help]\nEyeTrackVR-Overlay [a|b2]") == Strings{"a", "b2"});
    CHECK(overlay_modes("no modes here").empty());
}

TEST_CASE("the command names the program of this platform and the language") {
    i18n::init("de");
    try {
        const Strings command = overlay_command({"interactive", "--coverage=0.9"});
        CHECK(command == Strings{paths::to_utf8(overlay_executable()), "interactive", "--coverage=0.9", "--lang=de"});
    } catch (const OverlayMissing& e) {  // a source tree without the downloaded program
        CHECK(std::string(e.what()).find("run: python packaging/fetch_overlay.py") != std::string::npos);
    }
    i18n::init("en");
}

TEST_CASE("a toast shows its text and waits for the overlay to close") {
    RunEnv env;
    FakeOverlay fake;
    fake.preview = true;  // ready, then takes one command
    fake.quit_after = 1;
    RunTools tools = RunTools::real();
    tools.launch = fake.launcher();
    tools.supports = [](std::string_view mode) { return mode == "toast"; };
    announce(tools, "Refinement Applied!");
    CHECK(fake.commands() == Strings{"50 Refinement Applied!"});
    CHECK(env.sounds() == Strings{"applied.wav"});
    CHECK(fake.signal_port_free());
    // Something that was not applied: no tone, no success sound
    announce(tools, "Refinement not applied", false);
    CHECK(fake.commands() == Strings{"51 Refinement not applied"});
    CHECK(env.sounds().size() == 1);
}

TEST_CASE("a notice that can't be shown still plays its sound") {
    RunEnv env;
    FakeOverlay fake;  // ends at once, as without SteamVR
    RunTools tools = RunTools::real();
    tools.launch = fake.launcher();
    tools.supports = [](std::string_view) { return true; };
    CHECK_FALSE(show_toast(tools, "Refinement Applied!"));
    announce(tools, "Refinement Applied!");
    CHECK(env.sounds() == Strings{"applied.wav"});
    tools.supports = [](std::string_view) { return false; };
    tools.launch = [](const Strings&, double) -> std::unique_ptr<Overlay> { throw std::logic_error("launched"); };
    CHECK_FALSE(show_toast(tools, "Refinement Applied!"));
}
