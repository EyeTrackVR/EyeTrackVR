#include "fake_overlay.hpp"

#include <fmt/format.h>

#include <bit>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"
#include "doctest.h"

namespace etvr::test {
namespace {

constexpr const char* kScriptVariable = "ETVR_FAKE_OVERLAY";

int32_t big_endian(std::string_view bytes) {
    uint32_t value = 0;
    for (const char c : bytes.substr(0, 4)) value = (value << 8) | static_cast<uint8_t>(c);
    return static_cast<int32_t>(value);
}

// Speaks the protocol byte by byte, without the code under test
int run_program(const Json& script) {
    if (script["ignores_terminate"]) std::signal(SIGTERM, SIG_IGN);
    std::fputs(script["output"].get<std::string>().c_str(), stdout);
    std::fflush(stdout);
    const net::Endpoint app{net::kLoopback, script["signal_port"]};
    net::UdpSocket signals, commands;
    const auto signal = [&](int value) {
        signals.send_to(app, std::string{0, 0, static_cast<char>(value >> 8), static_cast<char>(value)});
    };

    const bool interactive = script["interactive"];
    if (interactive || script["preview"]) {
        commands.bind(net::kLoopback, script["command_port"]);
        std::ofstream record(paths::from_utf8(script["record"].get<std::string>()), std::ios::binary);
        signal(255);
        for (int count = 1;; ++count) {
            const auto received = commands.receive(10.0);
            if (!received) return 3;
            const std::string& data = received->data;
            const int32_t code = big_endian(data);
            std::string line = std::to_string(code);
            if (code == 50 || code == 51) {
                line += " " + data.substr(4);
                for (char& c : line) c = c == '\n' ? '|' : c;
            } else {
                for (size_t at = 4; at + 4 <= data.size(); at += 4) {
                    line += fmt::format(" {:.4f}", std::bit_cast<float>(big_endian(std::string_view(data).substr(at))));
                }
            }
            record << line << "\n" << std::flush;
            if (code == 200 || count == script["quit_after"]) return script["exit_code"];
            if (!interactive) continue;
            if (code == 110) signal(10);
            if (code == 111) signal(20);
            if (code == 119) signal(19);
        }
    }
    for (const int value : script["signals"]) {
        signal(value);
        sleep_s(0.05);
    }
    sleep_s(script["linger_s"]);
    return script["exit_code"];
}

}  // namespace

FakeOverlay::FakeOverlay() {
    net::UdpSocket first, second;
    first.bind(net::kLoopback, 0);
    second.bind(net::kLoopback, 0);
    signal_port_ = first.local().port;
    command_port_ = second.local().port;
}

OverlaySetup FakeOverlay::setup() const {
    OverlaySetup setup;
    setup.command = [](const std::vector<std::string>&) {
        return std::vector<std::string>{paths::to_utf8(paths::exe_path()), "--no-skip", "--test-case=the fake overlay program"};
    };
    const Json script{{"signals", signals},
                      {"linger_s", linger_s},
                      {"interactive", interactive},
                      {"preview", preview},
                      {"quit_after", quit_after},
                      {"ignores_terminate", ignores_terminate},
                      {"exit_code", exit_code},
                      {"output", output},
                      {"signal_port", signal_port_},
                      {"command_port", command_port_},
                      {"record", paths::to_utf8(folder() / "commands.txt")}};
    setup.spawn = [text = script.dump()](const process::SpawnOptions& options) {
        process::SpawnOptions with_script = options;
        with_script.env = process::environment();
        with_script.env->insert_or_assign(kScriptVariable, text);
        return process::spawn(with_script);
    };
    setup.signal_port = signal_port_;
    setup.command_port = command_port_;
    setup.log_dir = folder();
    return setup;
}

OverlayLauncher FakeOverlay::launcher() const {
    return [setup = setup()](const std::vector<std::string>& args, double timeout_s) -> std::unique_ptr<Overlay> {
        return std::make_unique<OverlaySession>(args, timeout_s, setup);
    };
}

std::string FakeOverlay::printed() const {
    std::ifstream file(folder() / "calibration-overlay.log", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

std::vector<std::string> FakeOverlay::commands() const {
    std::ifstream file(folder() / "commands.txt", std::ios::binary);
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) lines.push_back(line);
    return lines;
}

bool FakeOverlay::signal_port_free() const {
    // A program that failed to start may still be on its way out, with a copy of the socket
    return wait_until([this] {
        try {
            net::UdpSocket().bind(net::kLoopback, signal_port_);
            return true;
        } catch (const std::system_error&) {
            return false;
        }
    });
}

bool wait_until(const std::function<bool()>& holds) {
    for (const double deadline = now_s() + 10.0; now_s() < deadline; sleep_s(0.01)) {
        if (holds()) return true;
    }
    return false;
}

}  // namespace etvr::test

// Not a test: what FakeOverlay starts
TEST_CASE("the fake overlay program" * doctest::skip()) {
    const std::string script = etvr::paths::env(etvr::test::kScriptVariable);
    if (script.empty()) return;
    int code = 4;
    try {
        code = etvr::test::run_program(etvr::Json::parse(script));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fake overlay: %s\n", e.what());
    }
    std::fflush(stdout);
    std::_Exit(code);
}
