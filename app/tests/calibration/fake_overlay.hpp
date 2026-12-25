// A stand-in for the overlay program that speaks its UDP protocol in a process of its own: this test program, started again
#pragma once
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "calibration/overlay_launch.hpp"
#include "calibration/run_tools.hpp"
#include "platform/private_files.hpp"

namespace etvr::test {

// How it behaves and what it was told. Ports of its own, so that test programs can run side by side
class FakeOverlay {
public:
    FakeOverlay();

    std::vector<int> signals;      // sent 50 ms apart
    double linger_s = 0.0;         // how long it then runs
    bool interactive = false;      // instead: the interactive mode, until it is told to quit
    bool preview = false;          // instead: ready, then writes down its commands until it is told to quit
    int quit_after = 0;            // instead of waiting for that: ends after this many commands
    bool ignores_terminate = false;
    int exit_code = 0;
    std::string output = "fake overlay started\n";

    OverlaySetup setup() const;
    OverlayLauncher launcher() const;
    // What the program has printed so far; what it was told, one line each as in Headset::commands
    std::string printed() const;
    std::vector<std::string> commands() const;
    bool signal_port_free() const;  // waits a little for it
    const std::filesystem::path& folder() const { return folder_.path(); }

private:
    private_files::TempDir folder_{"etvr-overlay-"};
    uint16_t signal_port_ = 0;
    uint16_t command_port_ = 0;
};

// Polls until it holds, 10 s at most
bool wait_until(const std::function<bool()>& holds);

}  // namespace etvr::test
