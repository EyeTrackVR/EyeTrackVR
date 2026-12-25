// Finding, starting and talking to the in-VR overlay program, EyeTrackVR-Overlay (utils/overlay_launch.py)
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "platform/net.hpp"
#include "platform/process.hpp"

namespace etvr {

// UDP on 127.0.0.1. The overlay sends a signal as one big-endian int32. A command is a big-endian int32 code, then
// big-endian floats or UTF-8 text
inline constexpr uint16_t kOverlaySignalPort = 2112;   // the app listens
inline constexpr uint16_t kOverlayCommandPort = 2113;  // the overlay's interactive, preview and toast modes listen

// Interactive mode (the overlay's modes.cpp): the app places each dot
inline constexpr int32_t kSigPassRunning = 10;
inline constexpr int32_t kSigPassEnded = 19;
inline constexpr int32_t kSigDotHeld = 20;  // the dot has arrived
inline constexpr int32_t kSigReady = 255;   // also in the preview and toast modes
inline constexpr int32_t kCmdText = 50;     // + text. In the toast mode with the success tone
inline constexpr int32_t kCmdTextPlain = 51;  // + text. Toast mode only: without the tone
inline constexpr int32_t kCmdHideText = 98;
inline constexpr int32_t kCmdStartPass = 110;
inline constexpr int32_t kCmdDot = 111;  // + x, y in -1..1 of the range it draws in, y up
inline constexpr int32_t kCmdEndPass = 119;
inline constexpr int32_t kCmdGaze = 140;  // + tan(yaw), tan(elevation), openness 0..1. Preview mode only
inline constexpr int32_t kCmdQuit = 200;

inline constexpr size_t kHeadsetTextBytes = 400;  // the overlay shows no more of a text
// Lines as overlay text: whole lines are left out at the end until it fits, a single long one is cut between characters
std::string headset_text(std::vector<std::string> lines);

// What goes wrong with the overlay: it does not start, its port is taken, a socket fails (Python's OSError)
struct OverlayError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct OverlayMissing : OverlayError {  // no overlay program for this platform
    using OverlayError::OverlayError;
};
struct OverlayExited : OverlayError {  // it ended before the run was over
    using OverlayError::OverlayError;
};
struct OverlayTimeout : OverlayError {  // it sent nothing for too long
    using OverlayError::OverlayError;
};
// The app stopped waiting for the overlay. Not a failure, so not an OverlayError
struct OverlayStopped : std::exception {
    const char* what() const noexcept override { return "the overlay run was stopped"; }
};

// False once a run was asked to stop. An empty one never stops
using KeepGoing = std::function<bool()>;

// One run of the overlay program. OverlaySession is the real one; tests of the runs use their own.
// One thread uses it, the one that made it, except where a method says otherwise
class Overlay {
public:
    virtual ~Overlay() = default;  // as close()

    // The next signal. Blocks; looks at keep_going and at the program every 0.1 s.
    // Throws OverlayStopped, OverlayExited, or OverlayTimeout when nothing came for the session's timeout
    virtual int32_t recv(const KeepGoing& keep_going = {}) = 0;
    // The next signal within timeout_s (0: only one that is already here). For a caller that paces itself: it checks
    // neither the program nor the session's timeout
    virtual std::optional<int32_t> try_recv(double timeout_s) = 0;
    // Blocks for the given time. Throws OverlayStopped or OverlayExited
    virtual void pause(double seconds, const KeepGoing& keep_going = {}) = 0;

    // Any thread, until close(). Throw OverlayError when the socket fails, not when nobody listens
    virtual void send(int32_t code, std::initializer_list<float> values = {}) = 0;
    virtual void send_text(int32_t code, const std::string& text) = 0;

    // The program's exit code, nullopt while it runs. Any thread
    virtual std::optional<int> exit_code() = 0;
    // Whether it has sent anything: it got as far as SteamVR. Also valid after close()
    virtual bool signalled() const = 0;
    // What it has logged in this run so far, the gaze range it draws in among it. Also valid, and complete, after close()
    virtual std::string log_text() const = 0;

    // The run is complete: close() then gives the program time to end by itself
    virtual void finish() = 0;
    // Ends the program and frees the port. Blocks: up to 5 s after finish(), then up to 2 s before it is killed.
    // Again: nothing
    virtual void close() = 0;

    // Reads signals until this one arrives. Throws what recv() throws
    void wait_for(int32_t signal, const KeepGoing& keep_going = {});
};

// Throws OverlayError (OverlayMissing among them) when the overlay does not start
using OverlayLauncher = std::function<std::unique_ptr<Overlay>(const std::vector<std::string>& args, double timeout_s)>;

inline constexpr double kOverlayTimeoutS = 120.0;

// What a session runs on. The defaults are the real overlay's
struct OverlaySetup {
    std::function<std::vector<std::string>(const std::vector<std::string>& args)> command;  // empty: overlay_command
    process::Spawner spawn;                                                                 // empty: process::spawn
    uint16_t signal_port = kOverlaySignalPort;  // 0: any free one, see OverlaySession::signal_port
    uint16_t command_port = kOverlayCommandPort;
    std::filesystem::path log_dir;  // for calibration-overlay.log, the program's output. Empty: log::directory()
};

class OverlaySession final : public Overlay {
public:
    static constexpr double kPollS = 0.1;
    static constexpr double kFinishGraceS = 5.0;
    static constexpr double kTerminateGraceS = 2.0;

    // Binds the signal port and starts the program, e.g. {"interactive", "--coverage=0.9"}. timeout_s: how long recv()
    // waits for each signal. Throws OverlayError; nothing is left running then
    explicit OverlaySession(const std::vector<std::string>& args, double timeout_s = kOverlayTimeoutS, const OverlaySetup& setup = {});
    ~OverlaySession() override;
    OverlaySession(const OverlaySession&) = delete;
    OverlaySession& operator=(const OverlaySession&) = delete;

    int32_t recv(const KeepGoing& keep_going) override;
    std::optional<int32_t> try_recv(double timeout_s) override;
    void pause(double seconds, const KeepGoing& keep_going) override;
    void send(int32_t code, std::initializer_list<float> values) override;
    void send_text(int32_t code, const std::string& text) override;
    std::optional<int> exit_code() override;
    bool signalled() const override { return signalled_; }
    std::string log_text() const override;
    void finish() override { finished_ = true; }
    void close() override;

    uint16_t signal_port() const { return signal_port_; }

private:
    void send_bytes(const std::string& payload);

    const double timeout_s_;
    const uint16_t command_port_;
    uint16_t signal_port_ = 0;
    std::optional<net::UdpSocket> signals_;
    std::mutex command_mutex_;  // commands_
    std::optional<net::UdpSocket> commands_;
    std::shared_ptr<process::Child> child_;
    std::filesystem::path log_file_;  // empty when it could not be opened
    std::filesystem::path program_dir_;
    std::filesystem::file_time_type started_;  // older logs are another run's
    double deadline_ = 0.0;                    // now_s()
    bool signalled_ = false;
    bool finished_ = false;
};

// The OverlayLauncher of the app: an OverlaySession on the real program
std::unique_ptr<Overlay> launch_overlay(const std::vector<std::string>& args, double timeout_s = kOverlayTimeoutS);

// The program in paths::overlay_dir() (platform/bundle_paths.hpp). Throws OverlayMissing
std::filesystem::path overlay_executable();
// The program, args, and --lang=<the UI's language>. Throws OverlayMissing
std::vector<std::string> overlay_command(const std::vector<std::string>& args);

// App exit, any thread: ends every program an OverlaySession still runs, killing what is left after timeout_s in total.
// A run using one then gets OverlayExited
void stop_live_overlays(double timeout_s = 1.0);

// The modes a --help text lists ("EyeTrackVR-Overlay [9point|center|...]")
std::vector<std::string> overlay_modes(std::string_view usage);
// Whether the program has a mode. One without it would run its default calibration instead. The first call for a program
// runs it with --help (blocks up to 10 s), later ones answer from memory. Any thread; never throws
bool overlay_supports(std::string_view mode);
// The same for a given program, asked through `run`
bool overlay_supports(std::string_view mode, const std::filesystem::path& executable, const process::Runner& run);

// calibration_state::report_overlay_failure for what a run caught. overlay: the run's, nullptr when it did not start
void report_overlay_failure(const OverlayError& error, const Overlay* overlay, bool notify);

}  // namespace etvr
