#include "calibration/overlay_calibration.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <numbers>

#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/sound.hpp"

namespace etvr {
namespace {

const log::Logger logger("overlay_calibration");

constexpr int32_t kSigSample = 0;  // the ellipse mode's dot starts to circle
constexpr int32_t kSigDone = 9;
constexpr double kRangeScaleMax = 3.0;

double tan_deg(double degrees) { return std::tan(degrees * std::numbers::pi / 180.0); }

// ellipse_range_scale for the range this overlay run logged
std::pair<double, double> logged_ellipse_scale(const Overlay& overlay) {
    const auto range = smartcal::parse_overlay_gaze_range(overlay.log_text());
    const auto scale = ellipse_range_scale(range);
    if (!range) {
        logger.warning("Ellipse cal: the overlay did not report where it drew the dots; assuming its full range.");
    } else if (std::max(std::abs(scale.first - 1.0), std::abs(scale.second - 1.0)) > 0.01) {
        logger.info(
            "Ellipse cal: the dots spanned +-{:.1f} deg sideways and {:.1f}..{:.1f} deg elevation, less than the full "
            "range, so the fit is scaled {:.2f}x sideways and {:.2f}x vertically.",
            range->yaw, range->top, range->bottom, scale.first, scale.second);
    }
    return scale;
}

void finish_ellipse(ConfigStore& config) {
    config.edit([](Config& c) { c.settings.calib_mode = "classic"; });
    if (config.save()) play_sound(paths::resource("assets/audio/completed.wav"));
}

void run_ellipse(Overlay& overlay, std::span<CalibrationEye* const> eyes, ConfigStore& config, bool notify, const RunTools& tools) {
    std::optional<double> sampling_started;
    const auto ended_early = [&](const OverlayError& error) {
        logger.warning("Overlay ellipse calibration ended early: {}", error.what());
        report_overlay_failure(error, &overlay, notify);
        for (CalibrationEye* eye : eyes) eye->set_ellipse_sampling(false);
        if (!sampling_started || tools.now() - *sampling_started < kEllipsePartialMinS) return;
        const auto [sideways, vertical] = logged_ellipse_scale(overlay);
        bool saved = false;
        for (CalibrationEye* eye : eyes) {
            if (!eye->fit_ellipse(sideways, vertical)) continue;
            logger.info("Ellipse cal: partial fit saved from {} samples (overlay stopped)", eye->ellipse_samples());
            saved = true;
        }
        if (saved) finish_ellipse(config);
    };

    for (CalibrationEye* eye : eyes) eye->clear_ellipse_samples();
    while (true) {
        int32_t signal = 0;
        try {
            signal = overlay.recv();
        } catch (const OverlayTimeout& e) {
            return ended_early(e);
        } catch (const OverlayExited& e) {
            return ended_early(e);
        }
        if (signal == kSigSample) {
            logger.debug("Overlay ellipse calibration: sampling started");
            sampling_started = tools.now();
            for (CalibrationEye* eye : eyes) eye->set_ellipse_sampling(true);
        } else if (signal == kSigDone) {
            const auto [sideways, vertical] = logged_ellipse_scale(overlay);
            for (CalibrationEye* eye : eyes) {
                eye->set_ellipse_sampling(false);
                if (eye->fit_ellipse(sideways, vertical)) logger.info("Ellipse cal: fitted from {} samples", eye->ellipse_samples());
            }
            finish_ellipse(config);
            overlay.finish();
            return;
        }
    }
}

}  // namespace

std::pair<double, double> ellipse_range_scale(const std::optional<smartcal::OverlayGazeRange>& range) {
    if (!range) return {1.0, 1.0};
    const auto bounded = [](double scale) { return std::min(kRangeScaleMax, std::max(1.0 / kRangeScaleMax, scale)); };
    const auto height = [](const smartcal::OverlayGazeRange& r) { return tan_deg(r.top) - tan_deg(r.bottom); };
    const smartcal::OverlayGazeRange full;
    return {bounded(tan_deg(full.yaw) / tan_deg(range->yaw)), bounded(height(full) / height(*range))};
}

void center_overlay_calibrate(CalibrationEye& eye, ConfigStore& config, const RunTools& tools) {
    try {
        const std::unique_ptr<Overlay> overlay = tools.launch({"center"}, kOverlayTimeoutS);
        overlay->recv();  // the overlay's only signal: the centre dot was shown
        overlay->finish();
        overlay->close();
    } catch (const OverlayError& e) {
        logger.warning("Center-overlay calibration failed ({}). Make sure SteamVR is running.", e.what());
    }
    if (!calibration_state::recenter_in_progress()) config.edit([](Config& c) { c.settings.gui_recenter_eyes = false; });
    eye.stop_calibration();
}

void overlay_ellipse_calibrate(std::span<CalibrationEye* const> eyes, ConfigStore& config, bool notify, const RunTools& tools) {
    std::unique_ptr<Overlay> overlay;
    try {
        overlay = tools.launch({"ellipse"}, kOverlayTimeoutS);
        run_ellipse(*overlay, eyes, config, notify, tools);
    } catch (const OverlayError& e) {
        logger.warning("Ellipse overlay calibration error: {}", e.what());
        report_overlay_failure(e, overlay.get(), notify);
    } catch (const std::exception& e) {
        logger.error("Ellipse overlay calibration failed: {}", e.what());
    }
    for (CalibrationEye* eye : eyes) eye->set_ellipse_sampling(false);
    if (overlay) overlay->close();
}

}  // namespace etvr
