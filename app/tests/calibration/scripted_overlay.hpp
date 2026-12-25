// The overlay runs without the program and without waiting: an overlay that answers as the interactive mode does, on a clock
// that only moves when somebody sleeps, and an eye that looks at its dots
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "calibration/overlay_launch.hpp"
#include "calibration/run_tools.hpp"
#include "pipeline/calibration_eye.hpp"

namespace etvr::test {

inline constexpr const char* kFullRangeLine =
    "[INFO] Gaze range: centre=(0, 0) m (0\xC2\xB0 elev)  \xC2\xB1" "1.73205 m (\xC2\xB1" "40\xC2\xB0) x +0.803848/-2.5173 m "
    "(15\xC2\xB0..-40\xC2\xB0 elev)  coverage=0.7  cap=30\xC2\xB0 lat/15\xC2\xB0 up/40\xC2\xB0 down  lens-polygons=yes  ellipse-scale=1\n";

// What the overlays of a test did, and how the next one behaves. It outlives them
struct Headset {
    // -- how it behaves --
    std::string log = kFullRangeLine;
    std::vector<int32_t> signals{kSigReady};       // sent by itself, first of all
    std::optional<int> exit_after_signals;         // then it ends, with this code
    bool missing = false;                          // the program is not installed
    std::function<void(const std::string&)> on_command;  // sees every command as recorded below
    std::function<void(int32_t)> on_signal;        // sees every signal that is read

    // -- what happened --
    std::atomic<double> now{100.0};
    std::vector<std::vector<std::string>> launches;
    std::vector<std::string> commands;  // "111 0.0000 0.0000", "50 text|second line", "200"
    std::vector<cv::Point2d> looks;     // the dot shown last is where the eyes look
    int finished = 0;
    int closed = 0;

    RunTools tools() {
        RunTools tools = RunTools::real();
        tools.launch = [this](const std::vector<std::string>& args, double timeout_s) { return launch(args, timeout_s); };
        tools.supports = [](std::string_view) { return true; };
        tools.now = [this] { return now.load(); };
        tools.sleep = [this](double seconds) { now = now + seconds; };
        return tools;
    }

private:
    std::unique_ptr<Overlay> launch(const std::vector<std::string>& args, double timeout_s);
};

class ScriptedOverlay final : public Overlay {
public:
    ScriptedOverlay(Headset& headset, double timeout_s)
        : headset_(headset),
          timeout_s_(timeout_s),
          queue_(headset.signals.begin(), headset.signals.end()),
          code_after_(headset.exit_after_signals) {}
    ~ScriptedOverlay() override { close(); }

    int32_t recv(const KeepGoing& keep_going) override {
        if (keep_going && !keep_going()) throw OverlayStopped();
        if (const auto signal = try_recv(0.02)) return *signal;
        if (exit_code()) throw OverlayExited("exited");
        headset_.now = headset_.now + timeout_s_;
        throw OverlayTimeout("silent");
    }
    std::optional<int32_t> try_recv(double timeout_s) override {
        headset_.now = headset_.now + timeout_s;
        if (queue_.empty()) return std::nullopt;
        const int32_t signal = queue_.front();
        queue_.pop_front();
        signalled_ = true;
        if (headset_.on_signal) headset_.on_signal(signal);
        return signal;
    }
    void pause(double seconds, const KeepGoing& keep_going) override {
        for (double left = seconds; left > 0; left -= 0.05) {
            if (keep_going && !keep_going()) throw OverlayStopped();
            if (exit_code()) throw OverlayExited("exited");
            headset_.now = headset_.now + std::min(0.05, left);
        }
    }
    void send(int32_t code, std::initializer_list<float> values) override {
        std::string line = std::to_string(code);
        for (const float value : values) line += fmt::format(" {:.4f}", value);
        if (code == kCmdDot) headset_.looks = {{values.begin()[0], values.begin()[1]}};
        if (code == kCmdStartPass) queue_.push_back(kSigPassRunning);
        if (code == kCmdDot) queue_.push_back(kSigDotHeld);
        if (code == kCmdEndPass) queue_.push_back(kSigPassEnded);
        if (code == kCmdQuit) quit_ = true;
        record(line);
    }
    void send_text(int32_t code, const std::string& text) override {
        std::string line = std::to_string(code) + " " + text;
        for (char& c : line) c = c == '\n' ? '|' : c;
        record(line);
    }
    std::optional<int> exit_code() override {
        if (quit_) return 0;
        return queue_.empty() ? code_after_ : std::nullopt;
    }
    bool signalled() const override { return signalled_; }
    std::string log_text() const override { return headset_.log; }
    void finish() override { ++headset_.finished; }
    void close() override {
        if (!std::exchange(closed_, true)) ++headset_.closed;
    }

private:
    void record(const std::string& line) {
        headset_.commands.push_back(line);
        if (headset_.on_command) headset_.on_command(line);
    }

    Headset& headset_;
    const double timeout_s_;
    std::deque<int32_t> queue_;
    const std::optional<int> code_after_;
    std::atomic<bool> quit_{false};
    bool signalled_ = false;
    bool closed_ = false;
};

inline std::unique_ptr<Overlay> Headset::launch(const std::vector<std::string>& args, double timeout_s) {
    launches.push_back(args);
    if (missing) throw OverlayMissing("in-VR overlay binary not found");
    return std::make_unique<ScriptedOverlay>(*this, timeout_s);
}

// An eye whose tracker is a function of time. It has tracked every frame up to now whenever somebody looks
class ScriptedEye final : public CalibrationEye {
public:
    using Gaze = std::function<smartcal::Sample(double time)>;

    ScriptedEye(EyeId id, Headset& headset, Gaze gaze = {}, double frame_s = 0.01)
        : id_(id), headset_(headset), gaze_(std::move(gaze)), frame_s_(frame_s) {}

    EyeId eye_id() const override { return id_; }
    bool next_active() const override { return true; }
    smartcal::Calibration smart_calibration() const override { return calibration; }
    void set_gaze_fit(const smartcal::Transform& fit) override { calibration.fit = fit; }
    void set_lid_neutral(double lid) override { calibration.lid_neutral = lid; }
    void set_brow_neutral(double brow) override { calibration.brow_neutral = brow; }
    void clear_smart_calibration() override { calibration = {}; }

    void start_trace() override {
        frames_.clear();
        next_frame_ = frame_times.empty() ? headset_.now.load() : frame_times.front();
        tracing = true;
    }
    std::vector<TraceFrame> stop_trace() override {
        track();
        tracing = false;
        return std::exchange(frames_, {});
    }
    std::vector<TraceFrame> trace(double start, double end) const override {
        track();
        std::vector<TraceFrame> found;
        for (const TraceFrame& frame : frames_) {
            if (frame.time >= start && frame.time <= end) found.push_back(frame);
        }
        return found;
    }
    std::size_t trace_size() const override {
        track();
        return frames_.size();
    }

    void clear_ellipse_samples() override { samples = 0; }
    void set_ellipse_sampling(bool on) override {
        if (on) samples = samples_when_sampling;
        sampling = on;
    }
    std::size_t ellipse_samples() const override { return samples; }
    bool fit_ellipse(double sideways, double vertical) override {
        if (samples < 2) return false;
        ellipse_scale = {sideways, vertical};
        return true;
    }
    void stop_calibration() override { ++calibrations_stopped; }

    std::vector<double> frame_times;  // when the frames come. Empty: every frame_s from the start
    smartcal::Calibration calibration;
    bool tracing = false;
    std::size_t samples_when_sampling = 3;
    std::size_t samples = 7;  // of an earlier run
    bool sampling = false;
    std::optional<std::pair<double, double>> ellipse_scale;  // of the last fit
    int calibrations_stopped = 0;

private:
    void track() const {
        while (tracing && gaze_ && next_frame_ <= headset_.now) {
            frames_.push_back({next_frame_, gaze_(next_frame_)});
            if (frame_times.empty()) {
                next_frame_ += frame_s_;
            } else {
                next_frame_ = frames_.size() < frame_times.size() ? frame_times[frames_.size()] : std::numeric_limits<double>::infinity();
            }
        }
    }

    const EyeId id_;
    Headset& headset_;
    const Gaze gaze_;
    const double frame_s_;
    mutable std::vector<TraceFrame> frames_;
    mutable double next_frame_ = 0.0;
};

}  // namespace etvr::test
