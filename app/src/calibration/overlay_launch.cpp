#include "calibration/overlay_launch.hpp"

#include <fmt/ranges.h>

#include <algorithm>
#include <bit>
#include <fstream>
#include <map>
#include <system_error>
#include <utility>

#include "core/calibration_state.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"

namespace etvr {
namespace {

namespace fs = std::filesystem;

const log::Logger logger("overlay_launch");

constexpr double kHelpTimeoutS = 10.0;

void append_big_endian(std::string& out, uint32_t value) {
    for (const int shift : {24, 16, 8, 0}) out.push_back(static_cast<char>((value >> shift) & 0xFF));
}

// The signal at the start of a datagram, nullopt for one that is too short
std::optional<int32_t> signal_of(const std::string& data) {
    if (data.size() < 4) return std::nullopt;
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) value = (value << 8) | static_cast<uint8_t>(data[i]);
    return static_cast<int32_t>(value);
}

OverlayExited exited(int code) {
    return OverlayExited(fmt::format("calibration overlay exited with code {}; see calibration-overlay.log", code));
}

// Overlay programs still running, so that the app's exit can end them
struct Live {
    std::mutex mutex;
    std::vector<std::shared_ptr<process::Child>> children;
};
Live& live() {
    static auto& all = *new Live;  // never destroyed: a run may still end during exit
    return all;
}
void forget(const std::shared_ptr<process::Child>& child) {
    std::lock_guard lock(live().mutex);
    auto& children = live().children;
    std::erase(children, child);
}

// The program's output file, emptied. "" when it can't be written
fs::path open_overlay_log(const fs::path& folder) {
    const fs::path path = folder / "calibration-overlay.log";
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (std::ofstream(path, std::ios::trunc)) return path;
    logger.warning("Calibration overlay output not logged: can't write {}", paths::to_utf8(path));
    return {};
}

}  // namespace

std::string headset_text(std::vector<std::string> lines) {
    std::string text;
    while (true) {
        text = fmt::format("{}", fmt::join(lines, "\n"));
        if (text.size() <= kHeadsetTextBytes || lines.size() <= 1) break;
        lines.pop_back();
    }
    if (text.size() > kHeadsetTextBytes) {
        size_t end = kHeadsetTextBytes;
        while (end > 0 && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80) --end;
        text.resize(end);
    }
    return text;
}

void Overlay::wait_for(int32_t signal, const KeepGoing& keep_going) {
    while (recv(keep_going) != signal) {
    }
}

// -- the session --

OverlaySession::OverlaySession(const std::vector<std::string>& args, double timeout_s, const OverlaySetup& setup)
    : timeout_s_(timeout_s), command_port_(setup.command_port) {
    const std::vector<std::string> command = setup.command ? setup.command(args) : overlay_command(args);
    try {
        signals_.emplace();
        signals_->bind(net::kLoopback, setup.signal_port);
        signal_port_ = signals_->local().port;
        commands_.emplace();
    } catch (const std::system_error& e) {
        throw OverlayError(e.what());
    }
    log_file_ = open_overlay_log(setup.log_dir.empty() ? log::directory() : setup.log_dir);
    program_dir_ = paths::from_utf8(command.at(0)).parent_path();
    started_ = fs::file_time_type::clock::now();

    process::SpawnOptions options;
    options.args = command;
    options.directory = program_dir_;
    options.output_file = log_file_;
    try {
        child_ = setup.spawn ? setup.spawn(options) : process::spawn(options);
    } catch (const std::system_error& e) {
        // The second one: a Mac has only the overlay for Linux
        if (e.code() == std::errc::no_such_file_or_directory || e.code() == std::errc::executable_format_error) throw OverlayMissing(e.what());
        throw OverlayError(e.what());
    }
    {
        std::lock_guard lock(live().mutex);
        live().children.push_back(child_);
    }
    deadline_ = now_s() + timeout_s_;
}

OverlaySession::~OverlaySession() { close(); }

std::optional<int32_t> OverlaySession::try_recv(double timeout_s) {
    const double until = now_s() + timeout_s;
    while (true) {
        std::optional<net::Datagram> datagram;
        try {
            if (!signals_) throw OverlayError("the overlay session is closed");
            datagram = signals_->receive(std::max(0.0, until - now_s()));
        } catch (const std::system_error& e) {
            throw OverlayError(e.what());
        }
        if (!datagram) return std::nullopt;
        signalled_ = true;
        deadline_ = now_s() + timeout_s_;
        if (const auto signal = signal_of(datagram->data)) return signal;
    }
}

int32_t OverlaySession::recv(const KeepGoing& keep_going) {
    while (now_s() < deadline_) {
        if (keep_going && !keep_going()) throw OverlayStopped();
        if (const auto signal = try_recv(kPollS)) return *signal;
        if (const auto code = child_->poll()) {
            // It may have sent its last signal between the two looks, and a datagram can take a moment even on this PC
            if (const auto signal = try_recv(kPollS)) return *signal;
            throw exited(*code);
        }
    }
    throw OverlayTimeout(fmt::format("calibration overlay sent nothing for {:.0f} s", timeout_s_));
}

void OverlaySession::pause(double seconds, const KeepGoing& keep_going) {
    const double deadline = now_s() + seconds;
    while (now_s() < deadline) {
        if (keep_going && !keep_going()) throw OverlayStopped();
        if (const auto code = child_->poll()) throw exited(*code);
        sleep_s(std::min(0.05, deadline - now_s()));
    }
}

void OverlaySession::send(int32_t code, std::initializer_list<float> values) {
    std::string payload;
    append_big_endian(payload, static_cast<uint32_t>(code));
    for (const float value : values) append_big_endian(payload, std::bit_cast<uint32_t>(value));
    send_bytes(payload);
}

void OverlaySession::send_text(int32_t code, const std::string& text) {
    std::string payload;
    append_big_endian(payload, static_cast<uint32_t>(code));
    send_bytes(payload + text);
}

void OverlaySession::send_bytes(const std::string& payload) {
    std::lock_guard lock(command_mutex_);
    if (!commands_) throw OverlayError("the overlay session is closed");
    try {
        commands_->send_to({net::kLoopback, command_port_}, payload);
    } catch (const std::system_error& e) {
        throw OverlayError(e.what());
    }
}

std::optional<int> OverlaySession::exit_code() { return child_->poll(); }

std::string OverlaySession::log_text() const {
    constexpr const char* kOwnLog = "eyetrackvr_overlay.log";  // the overlay writes one of its own too
    std::error_code ec;
    std::vector<fs::path> files;
    if (!log_file_.empty()) files.push_back(log_file_);
    files.push_back(program_dir_ / kOwnLog);
    if (const fs::path temp = fs::temp_directory_path(ec); !ec) files.push_back(temp / kOwnLog);

    std::vector<std::string> texts;
    for (const fs::path& file : files) {
        const auto written = fs::last_write_time(file, ec);
        if (ec || written < started_ - std::chrono::seconds(1)) continue;
        try {
            texts.push_back(paths::read_file(file));
        } catch (const fs::filesystem_error&) {
            // Gone again, or not ours to read
        }
    }
    return fmt::format("{}", fmt::join(texts, "\n"));
}

void OverlaySession::close() {
    if (!child_->poll()) {
        if (finished_) child_->wait(kFinishGraceS);
        process::stop(*child_, kTerminateGraceS);
    }
    forget(child_);
    signals_.reset();
    std::lock_guard lock(command_mutex_);
    commands_.reset();
}

std::unique_ptr<Overlay> launch_overlay(const std::vector<std::string>& args, double timeout_s) {
    return std::make_unique<OverlaySession>(args, timeout_s);
}

// -- the program --

fs::path overlay_executable() {
    const fs::path folder = paths::overlay_dir();
    const fs::path path = folder / (os::kIsWindows ? "EyeTrackVR-Overlay.exe" : "EyeTrackVR-Overlay");
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        const std::string hint = paths::source_root().empty()
                                     ? "the app bundle is missing it"
                                     : fmt::format("run: python packaging/fetch_overlay.py {}", paths::to_utf8(folder.filename()));
        throw OverlayMissing(fmt::format("in-VR overlay binary not found at {}; {}", paths::to_utf8(path), hint));
    }
    return path;
}

std::vector<std::string> overlay_command(const std::vector<std::string>& args) {
    std::vector<std::string> command{paths::to_utf8(overlay_executable())};
    command.insert(command.end(), args.begin(), args.end());
    const std::string& language = i18n::active_language();
    command.push_back("--lang=" + (language.empty() ? std::string("en") : language));
    return command;
}

void stop_live_overlays(double timeout_s) {
    std::vector<std::shared_ptr<process::Child>> children;
    {
        std::lock_guard lock(live().mutex);
        children = live().children;
    }
    for (const auto& child : children) child->terminate();
    const double deadline = now_s() + timeout_s;
    for (const auto& child : children) {
        if (!child->wait(std::max(0.0, deadline - now_s()))) child->kill();
    }
}

std::vector<std::string> overlay_modes(std::string_view usage) {
    constexpr std::string_view kStart = "EyeTrackVR-Overlay [";
    for (size_t at = usage.find(kStart); at != std::string_view::npos; at = usage.find(kStart, at + 1)) {
        const std::string_view rest = usage.substr(at + kStart.size());
        const size_t end = rest.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789|");
        if (end == std::string_view::npos || end == 0 || rest[end] != ']') continue;
        std::vector<std::string> modes(1);
        for (const char c : rest.substr(0, end)) {
            if (c == '|') {
                modes.emplace_back();
            } else {
                modes.back().push_back(c);
            }
        }
        return modes;
    }
    return {};
}

bool overlay_supports(std::string_view mode) {
    try {
        return overlay_supports(mode, overlay_executable(), process::run);
    } catch (const std::exception&) {
        return false;
    }
}

bool overlay_supports(std::string_view mode, const fs::path& executable, const process::Runner& run) {
    static std::mutex mutex;
    static auto& known = *new std::map<std::pair<fs::path, fs::file_time_type>, std::vector<std::string>>;
    std::error_code ec;
    const auto written = fs::last_write_time(executable, ec);
    if (ec) return false;
    std::lock_guard lock(mutex);  // held while the program runs, so that it is asked once
    const auto [entry, added] = known.try_emplace({executable, written});
    if (added) {
        try {
            process::RunOptions options;
            options.timeout_s = kHelpTimeoutS;
            options.directory = executable.parent_path();
            options.capture = true;
            const process::RunResult result = run({paths::to_utf8(executable), "--help"}, options);
            if (result.timed_out) {
                logger.debug("Overlay usage text not read: no answer within {:.0f} s", kHelpTimeoutS);
            } else {
                entry->second = overlay_modes(result.out);
            }
        } catch (const std::exception& e) {
            logger.debug("Overlay usage text not read: {}", e.what());
        }
    }
    const auto& modes = entry->second;
    return std::find(modes.begin(), modes.end(), mode) != modes.end();
}

void report_overlay_failure(const OverlayError& error, const Overlay* overlay, bool notify) {
    using calibration_state::OverlayFailure;
    const bool missing = dynamic_cast<const OverlayMissing*>(&error);
    if (missing && os::kIsMac) {  // there is none for macOS: installing again would not help
        if (notify) calibration_state::notify_user("dfr.state_unsupported");
        return;
    }
    OverlayFailure failure = OverlayFailure::Other;
    if (missing) failure = OverlayFailure::MissingBinary;
    if (dynamic_cast<const OverlayExited*>(&error)) failure = OverlayFailure::Exited;
    calibration_state::report_overlay_failure(failure, overlay && overlay->signalled(), notify);
}

}  // namespace etvr
