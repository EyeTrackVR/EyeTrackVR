#include "calibration/gaze_preview.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numbers>

#include "core/i18n.hpp"
#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("gaze_preview");

constexpr double kReadyTimeoutS = 30.0;
constexpr double kPollS = 0.25;

double tan_deg(double degrees) { return std::tan(degrees * std::numbers::pi / 180.0); }

}  // namespace

GazePreviewStream::GazePreviewStream(const Settings& settings, Overlay& overlay, std::function<double()> now)
    : yaw_max_deg_(settings.gui_gaze_yaw_max_deg),
      pitch_up_deg_(settings.gui_gaze_pitch_up_deg),
      pitch_down_deg_(settings.gui_gaze_pitch_down_deg),
      invert_close_(settings.osc_invert_eye_close),
      overlay_(overlay),
      now_(std::move(now)) {}

void GazePreviewStream::feed(EyeId eye, const EyeInfo& info, bool single_eye) {
    if (!std::isfinite(info.x) || !std::isfinite(info.y) || !std::isfinite(info.blink)) return;
    const double now = now_();
    const double sent_openness = invert_close_ ? 1.0 - info.blink : info.blink;
    double x = 0.0, y = 0.0, openness = 0.0;
    int count = 0;
    {
        std::lock_guard lock(mutex_);
        if (single_eye) {
            for (auto& [id, sample] : eyes_) sample.time = -std::numeric_limits<double>::infinity();
        }
        eyes_[eye] = {info.x, info.y, sent_openness, now};
        for (const auto& [id, sample] : eyes_) {
            if (now - sample.time > kPreviewEyeStaleS) continue;
            x += sample.x;
            y += sample.y;
            openness += sample.openness;
            ++count;
        }
    }
    x /= count;
    y /= count;
    openness /= count;
    const double tan_x = x * tan_deg(yaw_max_deg_);
    const double tan_y = y * tan_deg(y >= 0.0 ? pitch_up_deg_ : pitch_down_deg_);
    send(kCmdGaze, {static_cast<float>(tan_x), static_cast<float>(tan_y), static_cast<float>(std::clamp(openness, 0.0, 1.0))});
}

void GazePreviewStream::send_text(const std::string& text) {
    try {
        overlay_.send_text(kCmdText, text);
    } catch (const OverlayError&) {
        // The overlay is gone: the run notices
    }
}

void GazePreviewStream::quit() { send(kCmdQuit, {}); }

void GazePreviewStream::send(int32_t code, std::initializer_list<float> values) {
    try {
        overlay_.send(code, values);
    } catch (const OverlayError&) {
        // As above
    }
}

void GazePreview::run(const Settings& settings, bool notify, const RunTools& tools) {
    if (stop_.is_set()) return;
    std::unique_ptr<Overlay> overlay;
    const auto publish = [this](GazePreviewStream* stream) {
        std::lock_guard lock(mutex_);
        stream_ = stream;
        streaming_ = stream != nullptr;
    };
    try {
        overlay = tools.launch({"preview"}, kReadyTimeoutS);
        overlay->wait_for(kSigReady, [this] { return !stop_.is_set(); });
        GazePreviewStream stream(settings, *overlay, tools.now);
        stream.send_text(tr("tracking.preview_panel"));
        publish(&stream);
        std::optional<int> exit_code;
        // The overlay sends nothing more: it runs until stopped or closed
        while (!stop_.wait_for(kPollS) && !(exit_code = overlay->exit_code())) {
        }
        publish(nullptr);
        if (exit_code) throw OverlayExited(fmt::format("calibration overlay exited with code {}", *exit_code));
        stream.quit();
        overlay->finish();
        overlay->close();
    } catch (const OverlayStopped&) {
        overlay->close();
    } catch (const OverlayError& e) {
        if (overlay) overlay->close();
        logger.warning("Gaze preview overlay stopped ({}). Make sure SteamVR is running.", e.what());
        report_overlay_failure(e, overlay.get(), notify);
    }
}

void GazePreview::feed(EyeId eye, const EyeInfo& info, bool single_eye) {
    if (!streaming_) return;
    std::lock_guard lock(mutex_);
    if (stream_) stream_->feed(eye, info, single_eye);
}

}  // namespace etvr
