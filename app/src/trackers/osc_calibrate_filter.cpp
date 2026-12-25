#include "trackers/osc_calibrate_filter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <locale>
#include <sstream>
#include <utility>

#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/sound.hpp"
#include "trackers/tracking_logger.hpp"

namespace etvr {
namespace {

const log::Logger logger("osc_calibrate_filter");

constexpr double kRecenterDelayS = 0.2;  // the eyes settle
constexpr double kDefaultMinCutoff = 0.0004;
constexpr double kDefaultBeta = 0.9;

void play_completed() { play_sound(paths::resource("assets/audio/completed.wav")); }

// Whatever locale the process runs in
std::optional<double> parse_number(const std::string& text) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double value = 0;
    if (!(in >> value)) return std::nullopt;
    in >> std::ws;
    if (!in.eof()) return std::nullopt;
    return value;
}

OneEuroFilter output_filter(double t) {
    OneEuroOptions options;
    options.min_cutoff = kDefaultMinCutoff;
    options.beta = kDefaultBeta;
    return OneEuroFilter({1.0, 1.0}, options, t);
}

}  // namespace

ClassicCalibration::ClassicCalibration(EyeId eye, ConfigStore& store, std::function<void()> center_overlay, EyeFalloff& pair,
                                       std::function<double()> clock)
    : eye_(eye),
      store_(store),
      center_overlay_(std::move(center_overlay)),
      pair_(pair),
      clock_(std::move(clock)),
      filter_(output_filter(clock_())) {}

void ClassicCalibration::warn_once(const char* problem) {
    if (std::exchange(warn_uncalibrated_, false)) logger.error("Eye {}: {}", static_cast<int>(eye_), problem);
}

bool ClassicCalibration::load_saved(const CameraConfig& camera) {
    if (!camera.calib_evecs || !camera.calib_axes || !camera.calib_XOFF) {
        warn_once("please calibrate eye(s).");
        return false;
    }
    const bool changed = !loaded_fit_ || loaded_fit_->axes != *camera.calib_axes || loaded_fit_->evecs != *camera.calib_evecs;
    // An unusable one is only tried (and logged) once
    if (!changed && (ellipse_.fitted() || !loaded_fit_->usable)) return true;
    const bool usable = ellipse_.init_from_save(*camera.calib_axes);
    if (changed) loaded_fit_ = SavedFit{*camera.calib_axes, *camera.calib_evecs, usable};
    if (!usable) warn_once("failed to load calibration data. Please recalibrate.");
    return true;
}

void ClassicCalibration::sample(cv::Point2d pupil, const CameraConfig& camera, bool has_saved) {
    ellipse_.add_sample(pupil.x, pupil.y);
    if (has_saved && loaded_fit_->usable) ellipse_.init_from_save(*camera.calib_axes);
}

void ClassicCalibration::store_fit(std::array<double, 2> axes, cv::Point2d center) {
    store_.edit([&](Config& c) {
        CameraConfig& camera = c.eye(eye_);
        camera.calib_evecs = {{1.0, 0.0}, {0.0, 1.0}};
        camera.calib_axes = {axes[0], axes[1]};
        camera.calib_XOFF = center.x;
        camera.calib_YOFF = center.y;
        // Whether the fit belongs to NEXT or to a pixel tracker
        camera.next_classic_calibration_active = c.settings.gui_NEXT || c.settings.gui_NEXT_BSB;
    });
}

cv::Point2d ClassicCalibration::finish_run(cv::Point2d pupil) {
    std::optional<std::array<double, 2>> axes;
    cv::Point2d center = pupil;
    {
        std::lock_guard lock(mutex_);
        if (ellipse_.fit_ellipse()) {
            axes = ellipse_.axes();
            center = *ellipse_.center();
        }
    }
    if (axes) {
        store_fit(*axes, center);
    } else {
        store_.edit([&](Config& c) {
            c.eye(eye_).calib_XOFF = center.x;
            c.eye(eye_).calib_YOFF = center.y;
        });
        logger.warning("Eye {}: calibration stopped without collecting samples. Ellipse calibration preserved, offset updated.",
                       static_cast<int>(eye_));
    }
    store_.save();
    if (axes) play_completed();
    return center;
}

std::optional<cv::Point2d> ClassicCalibration::recenter(const Config& config, cv::Point2d pupil, double now) {
    namespace state = calibration_state;
    // The other eye may have closed the request since the snapshot was taken
    if (!config.settings.gui_recenter_eyes || !store_.get()->settings.gui_recenter_eyes) {
        if (std::exchange(recenter_armed_at_, std::nullopt) && state::recenter_leave(eye_)) store_.save();
        return std::nullopt;
    }
    if (const int id = state::recenter_id(); !recenter_armed_at_ || recenter_id_ != id) {
        recenter_armed_at_ = now;
        recenter_id_ = id;
        state::recenter_arm(eye_);
    }
    const double waited = now - *recenter_armed_at_;
    std::optional<cv::Point2d> center;
    if (!state::recenter_done(eye_)) {
        center = pupil;
        store_.edit([&](Config& c) {
            c.eye(eye_).calib_XOFF = pupil.x;
            c.eye(eye_).calib_YOFF = pupil.y;
        });
        if (waited < kRecenterDelayS) return center;
        // Recentering also works without the SteamVR target
        if (config.settings.gui_use_overlay_cal && center_overlay_) center_overlay_();
        state::recenter_mark_done(eye_);
    }
    if (state::recenter_try_finish(store_, eye_, config.eye_display_id == EyeId::Both, waited)) {
        recenter_armed_at_.reset();
        store_.save();
        play_completed();
    }
    return center;
}

void ClassicCalibration::apply_filter_settings(const Settings& settings) {
    if (settings.gui_min_cutoff == filter_cutoff_text_ && settings.gui_speed_coefficient == filter_beta_text_) return;
    filter_cutoff_text_ = settings.gui_min_cutoff;
    filter_beta_text_ = settings.gui_speed_coefficient;
    const auto cutoff = parse_number(filter_cutoff_text_);
    const auto beta = parse_number(filter_beta_text_);
    // While a number is being typed the last ones stay
    if (cutoff && beta) filter_.set_params(*cutoff, *beta);
}

ClassicGaze ClassicCalibration::update(const Config& config, std::optional<cv::Point2d> pupil, double eye_openness) {
    const Settings& settings = config.settings;
    const CameraConfig& camera = config.eye(eye_);
    const double now = clock_();
    bool has_saved = false;
    bool run_ended = false;
    bool in_run = false;
    {
        std::lock_guard lock(mutex_);
        has_saved = load_saved(camera);
        if (!pupil) return last_;
        if (pupil->x == 0) pupil->x = 1;
        if (pupil->y == 0) pupil->y = 1;
        if (run_started_) {
            run_ended = now - *run_started_ >= settings.calibration_duration;
            in_run = !run_ended;
            if (run_ended) run_started_.reset();
            else sample(*pupil, camera, has_saved);
        }
    }

    std::optional<cv::Point2d> center;
    if (camera.calib_XOFF && camera.calib_YOFF) center = {*camera.calib_XOFF, *camera.calib_YOFF};
    if (run_ended) center = finish_run(*pupil);
    if (in_run && settings.gui_recenter_eyes) {
        store_.edit([](Config& c) { c.settings.gui_recenter_eyes = false; });
    }
    if (const auto moved = recenter(config, *pupil, now)) center = moved;

    cv::Point2d gaze;
    {
        std::lock_guard lock(mutex_);
        // Not on the frame that ended a run: camera still has the calibration from before it
        if (collecting_ && !run_started_ && !run_ended) sample(*pupil, camera, has_saved);
        gaze = ellipse_.normalize(*pupil, center, false);
    }
    const auto limited = [](cv::Point2d p) { return cv::Point2d(std::clamp(p.x, -1.0, 1.0), std::clamp(p.y, -1.0, 1.0)); };
    const cv::Point2d calibrated = limited(gaze);
    if (settings.gui_flip_y_axis) gaze.y = -gaze.y;
    if (eye_ == EyeId::Right ? settings.gui_flip_x_axis_right : settings.gui_flip_x_axis_left) gaze.x = -gaze.x;
    if (std::isfinite(gaze.x) && std::isfinite(gaze.y)) last_.dfr = gaze;

    pair_.set_openness(eye_, eye_openness);
    cv::Point2d output = limited(gaze);
    double speed = 0;
    if (settings.gui_outer_side_falloff || settings.gui_left_eye_dominant || settings.gui_right_eye_dominant) {
        speed = pair_.update_velocity(eye_, output, now);
        const double w = camera.roi_window_w;
        const double h = camera.roi_window_h;
        pair_.update_keypoint_noise(eye_, *pupil, std::sqrt(w * w + h * h));
    }
    output = pair_.apply(settings, eye_, output, speed, now);

    apply_filter_settings(settings);
    std::array<double, 2> filtered{output.x, output.y};
    filter_.filter(filtered, clock_());

    last_.x = filtered[0];
    last_.y = filtered[1];
    last_.velocity = pair_.velocity(eye_);
    if (TrackingLogger::shared().active()) log_frame(*pupil, calibrated);
    return last_;
}

void ClassicCalibration::log_frame(cv::Point2d pupil, cv::Point2d calibrated) const {
    TrackingLogRow row;
    row.t = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    row.eye = eye_ == EyeId::Left ? 'L' : 'R';
    row.cx = pupil.x;
    row.cy = pupil.y;
    row.cal_x = calibrated.x;
    row.cal_y = calibrated.y;
    row.out_x = last_.x;
    row.out_y = last_.y;
    row.kp_noise = pair_.keypoint_noise(eye_);
    row.velocity = last_.velocity;
    if (const auto latch = pair_.latched_eye()) row.latch = std::to_string(static_cast<int>(*latch));
    TrackingLogger::shared().record(row);
}

void ClassicCalibration::start_run() {
    std::lock_guard lock(mutex_);
    ellipse_.clear_samples();
    run_started_ = clock_();
}

void ClassicCalibration::cancel_run() {
    std::lock_guard lock(mutex_);
    run_started_.reset();
}

bool ClassicCalibration::run_active() const {
    std::lock_guard lock(mutex_);
    return run_started_.has_value();
}

void ClassicCalibration::clear_samples() {
    std::lock_guard lock(mutex_);
    ellipse_.clear_samples();
}

void ClassicCalibration::set_collecting(bool on) {
    std::lock_guard lock(mutex_);
    collecting_ = on;
}

bool ClassicCalibration::collecting() const {
    std::lock_guard lock(mutex_);
    return collecting_;
}

size_t ClassicCalibration::sample_count() const {
    std::lock_guard lock(mutex_);
    return ellipse_.sample_count();
}

bool ClassicCalibration::fit_and_save(double scale_x, double scale_y) {
    std::array<double, 2> axes;
    cv::Point2d center;
    {
        std::lock_guard lock(mutex_);
        if (ellipse_.sample_count() < 2 || !ellipse_.fit_ellipse()) return false;
        ellipse_.scale_axes(scale_x, scale_y);
        axes = *ellipse_.axes();
        center = *ellipse_.center();
    }
    store_fit(axes, center);
    store_.save();
    return true;
}

}  // namespace etvr
