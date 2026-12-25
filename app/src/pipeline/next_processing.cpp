#include "pipeline/next_processing.hpp"

#include <algorithm>
#include <cmath>
#include <locale>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "camera/quest_link.hpp"
#include "core/calibration_state.hpp"
#include "core/log.hpp"
#include "core/runtime_state.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_view.hpp"
#include "next/quest_next.hpp"

namespace etvr {
namespace {

const log::Logger logger("next_processing");

constexpr double kRecenterDelayS = 0.2;  // the gaze is held this long before it becomes the centre
constexpr double kLogEveryS = 5.0;
constexpr double kClosedBelow = 0.08;

double setting_number(const std::string& text) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double value = 0;
    if (!(in >> value) || !(in >> std::ws).eof()) throw std::invalid_argument("not a number in the filter settings: '" + text + "'");
    return value;
}

// NaN stays NaN
double clip(double value, double limit) { return std::clamp(value, -limit, limit); }

cv::Mat as_bgr(const cv::Mat& picture) {
    if (picture.channels() != 1) return picture;
    cv::Mat bgr;
    cv::cvtColor(picture, bgr, cv::COLOR_GRAY2BGR);
    return bgr;
}

std::string list_text(const std::vector<double>& values) {
    std::string out = "[";
    for (const double value : values) out += fmt::format("{}{}", out.size() > 1 ? ", " : "", value);
    return out + "]";
}

}  // namespace

bool next_lid_wanted(const Settings& settings) { return settings.gui_NEXT_lid && !next_selected(settings) && !settings.gui_LEAP; }

// ---- Eyelids

LidThresholds lid_thresholds_for_eye(const Settings& settings, EyeId eye) {
    if (eye == EyeId::Left) return {settings.leap_lid_close_threshold_left, settings.leap_lid_widen_threshold_left};
    return {settings.leap_lid_close_threshold_right, settings.leap_lid_widen_threshold_right};
}

bool next_eyelid_tuning_active(const Settings& settings, EyeId eye) {
    const LidThresholds thresholds = lid_thresholds_for_eye(settings, eye);
    return std::abs(thresholds.close - kDefaultLidCloseThreshold) > 1e-9 || std::abs(thresholds.widen - kDefaultLidWidenThreshold) > 1e-9;
}

double remap_lid_openness(double raw, const LidThresholds& thresholds) {
    constexpr double kWide = 0.75, kFull = 0.95;
    raw = std::clamp(raw, 0.0, 1.0);
    const double close = std::clamp(thresholds.close, 0.0, 0.99);
    double widen = std::clamp(thresholds.widen, 0.0, 1.0);
    if (widen <= close) widen = std::min(1.0, close + 1e-3);
    if (raw <= close) return 0.0;
    if (raw >= 1.0) return kFull;
    if (raw < widen) return (raw - close) / (widen - close) * kWide;
    return kWide + (raw - widen) / (1.0 - widen) * (kFull - kWide);
}

ExpressionTransform::Openness NextExpressionTransform::openness(double eyelid, double squeeze) const {
    Openness out;
    out.calibrated = smartcal::neutral_apply(eyelid * std::max(0.0, 1.0 - squeeze), lid_neutral_, smartcal::kLidTarget);
    out.tuned = tuning_ ? remap_lid_openness(out.calibrated, *tuning_) : out.calibrated;
    return out;
}

double NextExpressionTransform::brow(double eyebrow) const {
    return smartcal::neutral_apply(eyebrow, brow_neutral_, smartcal::kBrowTarget);
}

// ---- One eye

NextModels NextModels::real() {
    NextModels models;
    models.coordinator = [](std::string_view variant, bool use_gpu) { return get_stereo_coordinator(variant, use_gpu); };
    models.runner = [](const std::string& variant, bool use_gpu, EyeId eye) {
        return std::make_unique<NextRunner>(variant, use_gpu, eye);
    };
    models.generation = coordinator_generation;
    models.remote = remote_coordinator;
    return models;
}

struct NextProcessing::Impl {
    using CalibrationPtr = std::shared_ptr<const smartcal::Calibration>;

    // How the picture was cut out of the frame
    struct Turn {
        int quarter = 0;
        bool bigscreen = false;
        std::optional<NextView> view;
        bool operator==(const Turn&) const = default;
    };
    struct Picture {
        cv::Mat raw;  // held, so no other frame gets its address
        std::string setup;
        int angle = 0;
        std::optional<NextView> view;
        cv::Mat bgr;
    };
    // The calibration a recenter was made under
    struct Mapping {
        std::optional<std::string> model;
        std::string gaze_space;
        std::optional<smartcal::Transform> fit;
        std::optional<std::string> refinement;
    };

    Impl(EyeId eye, ConfigStore& store, NextModels models, std::function<double()> clock)
        : eye(eye), store(store), models(std::move(models)), clock(std::move(clock)),
          raw_lid_key("raw_lid_" + std::to_string(static_cast<int>(eye))) {
        smartcal::Calibration stored = smartcal::stored_calibration(store.get()->eye(eye));
        if (stored.fit && !smartcal::transform_is_sane(*stored.fit)) {
            logger.warning("NEXT smart cal (eye {}): stored transform W={} B={} warp={} is degenerate - ignoring it. Re-run NEXT Smart "
                           "Calib to fit a new one.",
                           static_cast<int>(eye), list_text(stored.fit->w), list_text(stored.fit->b),
                           stored.fit->warp.empty() ? "None" : stored.fit->warp);
            stored.fit.reset();
            store.edit([eye](Config& config) {
                CameraConfig& camera = config.eye(eye);
                camera.next_smartcal_w.reset();
                camera.next_smartcal_b.reset();
                camera.next_smartcal_warp.reset();
            });
        }
        calibration = std::make_shared<const smartcal::Calibration>(std::move(stored));
    }

    // ---- Models

    const std::shared_ptr<StereoNextCoordinator>& find_coordinator(const std::string& variant, bool use_gpu, const CaptureSource& source) {
        const std::int64_t generation = models.generation();
        if (found && found_variant == variant && found_gpu == use_gpu && found_generation == generation && found_source == source)
            return coordinator;
        coordinator = models.coordinator(variant, use_gpu);
        if (is_quest_source(source)) coordinator = models.remote(coordinator);
        found = true;
        found_variant = variant;
        found_gpu = use_gpu;
        found_generation = models.generation();
        found_source = source;
        return coordinator;
    }

    void forget_coordinator() {
        found = false;
        coordinator.reset();
    }

    cv::Mat picture(const cv::Mat& raw, const Config& config) {
        const std::string& setup = config.settings.gui_setup_mode;
        const int angle = config.eye(eye).rotation_angle;
        const auto view = next_view(config.settings, config.eye(eye));
        if (last_picture && last_picture->raw.data == raw.data && last_picture->raw.size() == raw.size() &&
            last_picture->setup == setup && last_picture->angle == angle && last_picture->view == view)
            return last_picture->bgr;
        last_picture = Picture{raw, setup, angle, view, as_bgr(eye_frame(raw, setup, eye == EyeId::Left, angle, view))};
        return last_picture->bgr;
    }

    void set_shared(bool shared) {
        if (shared_model == shared) return;
        shared_model = shared;
        squint_hold.reset();
        if (!shared && runner) runner->reset_history();
        logger.info("NEXT {}: {} model", eye == EyeId::Left ? "LEFT" : "RIGHT", shared ? "shared Hybrid/stereo" : "per-eye");
    }

    // The model of this frame: its calibration comes into effect when it is not the one of the last frame
    void use_model(const std::string& path, const std::string& space) {
        if (path == model_path && space == model_space) return;
        const std::optional<std::string> name = calibration_model_name(path);
        std::lock_guard lock(mutex);
        model_path = path;
        model_space = space;
        if (!name || name == model) return;
        model = name;
        fit_mismatch_logged = false;
        calibration = std::make_shared<const smartcal::Calibration>(smartcal::calibration_for_model(store.get()->eye(eye), *name, eye));
    }

    std::optional<NextFrame> infer(const cv::Mat& raw, std::optional<double> capture_ts, const Config& config) {
        const Settings& settings = config.settings;
        const CameraConfig& camera = config.eye(eye);
        if (settings.gui_min_cutoff != cutoff_text || settings.gui_speed_coefficient != beta_text) {
            cutoff = setting_number(settings.gui_min_cutoff);
            beta = setting_number(settings.gui_speed_coefficient);
            cutoff_text = settings.gui_min_cutoff;
            beta_text = settings.gui_speed_coefficient;
        }
        const cv::Mat bgr = picture(raw, config);
        const std::string variant = variant_from_settings(settings);
        const auto& shared = find_coordinator(variant, settings.gui_use_gpu, camera.capture_source);
        if (!shared && is_quest_source(camera.capture_source)) return std::nullopt;

        const bool bigscreen = settings.gui_setup_mode == "bigscreen";
        const Turn now_turned{quarter_turn(camera.rotation_angle), bigscreen, last_picture->view};
        if (turn && *turn != now_turned) {
            if (runner) runner->reset_history();
            if (shared) shared->reset_eye(eye);
        }
        turn = now_turned;

        refinement = shared ? shared->refinement() : nullptr;
        if (refinement) refinement->sync(settings);
        if (shared) {
            shared->set_paired(bigscreen || settings.gui_setup_mode == "frame");
            shared->submit(eye, bgr, capture_ts);
            if (shared->supports_single_eye() || shared->peer_active(eye)) return infer_shared(*shared, settings);
        }

        set_shared(false);
        if (!runner) runner = models.runner(variant, settings.gui_use_gpu, eye);
        use_model(runner->model_path(), runner->gaze_space());
        NextFrame frame;
        frame.output = runner->run(bgr, cutoff, beta);
        frame.raw_gaze = runner->raw_gaze();
        frame.pupil = runner->pupil();
        return frame;
    }

    NextFrame infer_shared(StereoNextCoordinator& shared, const Settings& settings) {
        set_shared(true);
        use_model(shared.info().path, shared.info().gaze_space);
        NextFrame frame;
        frame.output = shared.run(eye, cutoff, beta);
        frame.served = shared.served_pass(eye);
        frame.coupler = shared.expression_coupler();
        const SharedPass* served = frame.served.get();
        frame.raw_gaze = served && served->raw_gaze ? served->raw_gaze : shared.raw_gaze();
        frame.dfr_gaze = served && served->dfr_gaze ? served->dfr_gaze : shared.dfr_gaze();
        if (!served) return frame;
        frame.pupil = served->pupil_of(eye);
        const GazeMode mode = gaze_mode_from_settings(settings);
        if (mode == GazeMode::Fused || !served->eye_gaze) return frame;
        const EyeId dominant = dominant_eye_from_settings(settings);
        const cv::Point2d gaze = select_eye_gaze(*served->eye_gaze, eye, mode, dominant);
        frame.output.gaze_x = gaze.x;
        frame.output.gaze_y = gaze.y;
        if (served->raw_eye_gaze) frame.raw_gaze = select_eye_gaze(*served->raw_eye_gaze, eye, mode, dominant);
        if (served->dfr_eye_gaze) frame.dfr_gaze = select_eye_gaze(*served->dfr_eye_gaze, eye, mode, dominant);
        frame.recenter_gaze = select_eye_gaze(*served->eye_gaze, dominant, GazeMode::Dominant, dominant);
        return frame;
    }

    // ---- From model outputs to the user's

    cv::Point2d gaze_out(cv::Point2d raw, const smartcal::Calibration& cal, const Settings& settings) {
        if (cal.fit) {
            const std::string made_on = cal.gaze_space && !cal.gaze_space->empty() ? *cal.gaze_space : "norm";
            if (made_on == model_space) return smartcal::gaze(*cal.fit, raw, settings);
            if (!std::exchange(fit_mismatch_logged, true)) {
                logger.warning("NEXT smart cal (eye {}): the stored fit was made on a model with {} gaze and this model outputs {} gaze; "
                               "ignoring it. Re-run NEXT Smart Calib.",
                               static_cast<int>(eye), made_on, model_space);
            }
        }
        return smartcal::tangents_to_gaze(model_space == "tan" ? raw : smartcal::model_gaze_to_tangents(raw, settings), settings);
    }

    // Calibrated, within +-kNextDfrGazeLimit, with the user's flips
    cv::Point2d calibrate(cv::Point2d raw, const smartcal::Calibration& cal, const Settings& settings) {
        cv::Point2d gaze = gaze_out(raw, cal, settings);
        gaze.x = clip(gaze.x, kNextDfrGazeLimit);
        gaze.y = clip(gaze.y, kNextDfrGazeLimit);
        if (eye == EyeId::Right ? settings.gui_flip_x_axis_right : settings.gui_flip_x_axis_left) gaze.x = -gaze.x;
        if (settings.gui_flip_y_axis) gaze.y = -gaze.y;
        return gaze;
    }

    std::shared_ptr<const NextExpressionTransform> expression_transform(const smartcal::Calibration& cal, const Settings& settings) const {
        const bool neutrals = settings.gui_NEXT_calib_lids_brows && !(refinement && refinement->expression_active(eye));
        std::optional<LidThresholds> tuning;
        if (next_eyelid_tuning_active(settings, eye)) tuning = lid_thresholds_for_eye(settings, eye);
        return std::make_shared<const NextExpressionTransform>(neutrals ? cal.lid_neutral : std::nullopt,
                                                               neutrals ? cal.brow_neutral : std::nullopt, tuning);
    }

    void take_centre(cv::Point2d gaze, const smartcal::Calibration& cal, const Settings& settings) {
        centre = gaze;
        if (!centred_under || !same_mapping(*centred_under, cal, settings))
            centred_under = Mapping{model, model_space, cal.fit, settings.next_refine_gaze};
    }

    bool same_mapping(const Mapping& then, const smartcal::Calibration& cal, const Settings& settings) const {
        return then.model == model && then.gaze_space == model_space && then.fit == cal.fit && then.refinement == settings.next_refine_gaze;
    }

    // Answers a recenter request and brings the offset up to date. shared: both eyes read one model pass
    void recenter(cv::Point2d gaze, bool shared, const smartcal::Calibration& cal, const Config& config) {
        namespace state = calibration_state;
        const Settings& settings = config.settings;
        const int request = state::recenter_id();
        // Read live: the other eye may have closed the request since this frame's snapshot
        if (store.get()->settings.gui_recenter_eyes) {
            const double now = clock();
            if (!armed_at || answered_request != request) {
                armed_at = now;
                answered_request = request;
                state::recenter_arm_next(eye);
            }
            const double held = now - *armed_at;
            if (!state::recenter_done(eye)) take_centre(gaze, cal, settings);
            if (held >= kRecenterDelayS) {
                const auto step = state::recenter_finish_next(store, eye, config.eye_display_id == EyeId::Both, answered_request,
                                                              {gaze.x, gaze.y}, shared, held);
                if (step.centre) centre = cv::Point2d(step.centre->x, step.centre->y);
                if (step.finished) armed_at.reset();
            }
        } else {
            armed_at.reset();
            // The other eye closed a request that this one saw no frame of
            if (shared && answered_request != request) {
                if (const auto missed = state::recenter_shared_centre(); missed && missed->request == request) {
                    answered_request = request;
                    take_centre({missed->gaze.x, missed->gaze.y}, cal, settings);
                }
            }
        }
        if (!centre) return;
        if (!same_mapping(*centred_under, cal, settings)) {
            centre.reset();
            centred_under.reset();
            offset = {};
            state::clear_recenter_shared_centre();
            logger.info("NEXT recenter (eye {}): dropped, the gaze calibration changed.", static_cast<int>(eye));
            return;
        }
        offset = calibrate(*centre, cal, settings);
    }

    double hold_squint(double y, double openness, const NextFrame& frame, const Settings& settings) {
        if (!settings.gui_NEXT_squint_y_hold) {
            squint_hold.reset();
            return y;
        }
        if (!squint_hold) squint_hold.emplace();
        // The fused gaze stays good while either eye is open
        if (frame.coupler && frame.served && gaze_mode_from_settings(settings) != GazeMode::Independent) {
            if (const auto peer = frame.coupler->peer_openness(eye, *frame.served)) openness = std::max(openness, *peer);
        }
        return squint_hold->apply(y, openness, clock());
    }

    NextEyeState apply(const NextFrame& frame, const Config& config) {
        const Settings& settings = config.settings;
        const NextEyeOutput& output = frame.output;
        const cv::Point2d model_gaze(output.gaze_x, output.gaze_y);
        CalibrationPtr cal;
        {
            std::lock_guard lock(mutex);
            cal = calibration;
            if (recording) {
                const cv::Point2d raw = frame.raw_gaze.value_or(model_gaze);
                recording->push_back({clock(), {raw.x, raw.y, output.eyelid * std::max(0.0, 1.0 - output.squeeze), output.eyebrow}});
            }
        }

        NextEyeState out;
        out.squeeze = output.squeeze;
        out.pupil = frame.pupil;
        const cv::Point2d gaze = calibrate(model_gaze, *cal, settings);
        out.raw_x = clip(gaze.x, 1.0);
        out.raw_y = clip(gaze.y, 1.0);

        const auto transform = expression_transform(*cal, settings);
        const auto openness = transform->openness(output.eyelid, output.squeeze);
        out.openness = openness.tuned;
        out.eyebrow = transform->brow(output.eyebrow);
        runtime_state::set_value(raw_lid_key, openness.calibrated);

        recenter(frame.recenter_gaze.value_or(model_gaze), frame.coupler != nullptr, *cal, config);
        out.x = clip(gaze.x - offset.x, 1.0);
        out.y = clip(gaze.y - offset.y, 1.0);
        out.dfr_x = out.x;
        out.dfr_y = out.y;
        if (const auto& unfiltered = frame.dfr_gaze ? frame.dfr_gaze : frame.raw_gaze) {
            const cv::Point2d dfr = calibrate(*unfiltered, *cal, settings) - offset;
            out.dfr_x = dfr.x;
            out.dfr_y = dfr.y;
        }

        if (frame.coupler) {
            frame.coupler->publish(eye, transform);
            const SyncRange lids = lid_sync_range(settings.gui_NEXT_lid_sync), brows = brow_sync_range(settings.gui_NEXT_brow_sync);
            if (frame.served && (lids.separate_above > 0 || brows.separate_above > 0)) {
                if (const auto coupled = frame.coupler->couple(eye, *frame.served, lids, brows)) {
                    out.openness = coupled->openness;
                    out.eyebrow = coupled->brow;
                }
            }
        }
        if (out.openness < kClosedBelow) out.openness = 0.0;
        out.y = hold_squint(out.y, out.openness, frame, settings);
        return out;
    }

    std::optional<double> lid(const cv::Mat& raw, std::optional<double> capture_ts, const Config& config) {
        std::optional<NextFrame> frame;
        try {
            frame = infer(raw, capture_ts, config);
        } catch (const std::exception& e) {
            const double now = clock();
            if (!lid_error_logged || now - *lid_error_logged >= kLogEveryS) {
                lid_error_logged = now;
                logger.error("NEXT lid failed on a frame ({}); eyelid not updated: {}", static_cast<int>(eye), e.what());
            }
        }
        if (!frame) return std::nullopt;
        CalibrationPtr cal;
        {
            std::lock_guard lock(mutex);
            cal = calibration;
        }
        const auto openness = expression_transform(*cal, config.settings)->openness(frame->output.eyelid, frame->output.squeeze);
        runtime_state::set_value(raw_lid_key, openness.calibrated);
        return openness.tuned < kClosedBelow ? 0.0 : openness.tuned;
    }

    // ---- The calibration, from any thread

    // Stores a part as made on the running model, and puts it to use
    void change_calibration(const std::function<void(CameraConfig&)>& store_part, const std::function<void(smartcal::Calibration&)>& use) {
        std::lock_guard lock(mutex);
        store.edit([&](Config& config) {
            smartcal::claim_for_model(config.eye(eye), model);
            store_part(config.eye(eye));
        });
        smartcal::Calibration next = *calibration;
        use(next);
        calibration = std::make_shared<const smartcal::Calibration>(std::move(next));
    }

    const EyeId eye;
    ConfigStore& store;
    const NextModels models;
    const std::function<double()> clock;
    const std::string raw_lid_key;

    // Tracking thread only
    std::unique_ptr<NextRunner> runner;
    std::optional<std::pair<std::string, bool>> prepared;  // variant, GPU
    std::shared_ptr<StereoNextCoordinator> coordinator;    // the answer to what is in the next five
    bool found = false;
    std::string found_variant;
    bool found_gpu = false;
    std::int64_t found_generation = 0;
    CaptureSource found_source;
    std::shared_ptr<NextRefinement> refinement;
    std::optional<Picture> last_picture;
    std::optional<Turn> turn;
    std::optional<bool> shared_model;
    std::string cutoff_text, beta_text;  // the settings behind the two numbers
    double cutoff = 0.0, beta = 0.0;
    std::string model_path;
    bool fit_mismatch_logged = false;
    std::optional<SquintYHold> squint_hold;
    std::optional<double> lid_error_logged;
    std::optional<double> armed_at;  // when this eye first saw the open recenter request
    int answered_request = 0;
    std::optional<cv::Point2d> centre;  // model gaze
    std::optional<Mapping> centred_under;
    cv::Point2d offset;

    // calibration and recording. The other two are written by the tracking thread only, which reads them without it
    mutable std::mutex mutex;
    CalibrationPtr calibration;  // never null
    std::optional<std::vector<TraceFrame>> recording;
    std::optional<std::string> model;
    std::string model_space = "norm";
};

NextProcessing::NextProcessing(EyeId eye, ConfigStore& store, NextModels models, std::function<double()> clock)
    : impl_(std::make_unique<Impl>(eye, store, std::move(models), std::move(clock))) {}
NextProcessing::~NextProcessing() = default;

void NextProcessing::prepare(const Settings& settings) {
    const std::string variant = variant_from_settings(settings);
    if (impl_->prepared && impl_->prepared->first == variant && impl_->prepared->second == settings.gui_use_gpu) return;
    impl_->prepared.reset();
    impl_->runner.reset();
    const auto shared = impl_->models.coordinator(variant, settings.gui_use_gpu);
    // Both eyes share a hybrid model, also with one camera
    if (!shared || !shared->supports_single_eye()) impl_->runner = impl_->models.runner(variant, settings.gui_use_gpu, impl_->eye);
    impl_->prepared.emplace(variant, settings.gui_use_gpu);
}

void NextProcessing::unload() {
    impl_->runner.reset();
    impl_->prepared.reset();
    end_frames();
}

void NextProcessing::end_frames() {
    impl_->forget_coordinator();
    impl_->last_picture.reset();
}

std::optional<NextFrame> NextProcessing::infer(const cv::Mat& raw, std::optional<double> capture_ts, const Config& config) {
    return impl_->infer(raw, capture_ts, config);
}

NextEyeState NextProcessing::apply(const NextFrame& frame, const Config& config) { return impl_->apply(frame, config); }

std::optional<double> NextProcessing::lid(const cv::Mat& raw, std::optional<double> capture_ts, const Config& config) {
    return impl_->lid(raw, capture_ts, config);
}

cv::Mat NextProcessing::picture(const cv::Mat& raw, const Config& config) { return impl_->picture(raw, config); }

smartcal::Calibration NextProcessing::smart_calibration() const {
    std::lock_guard lock(impl_->mutex);
    return *impl_->calibration;
}

void NextProcessing::set_gaze_fit(const smartcal::Transform& fit) {
    impl_->change_calibration([&](CameraConfig& camera) { smartcal::store_fit(camera, fit, impl_->model_space); },
                              [&](smartcal::Calibration& cal) {
                                  cal.fit = fit;
                                  cal.gaze_space = impl_->model_space;
                              });
}

void NextProcessing::set_lid_neutral(double lid) {
    impl_->change_calibration([&](CameraConfig& camera) { camera.next_smartcal_lid_neutral = lid; },
                              [&](smartcal::Calibration& cal) { cal.lid_neutral = lid; });
}

void NextProcessing::set_brow_neutral(double brow) {
    impl_->change_calibration([&](CameraConfig& camera) { camera.next_smartcal_brow_neutral = brow; },
                              [&](smartcal::Calibration& cal) { cal.brow_neutral = brow; });
}

void NextProcessing::clear_smart_calibration() {
    std::lock_guard lock(impl_->mutex);
    impl_->store.edit([&](Config& config) { smartcal::clear_calibration(config.eye(impl_->eye)); });
    impl_->calibration = std::make_shared<const smartcal::Calibration>();
}

void NextProcessing::start_trace() {
    std::lock_guard lock(impl_->mutex);
    impl_->recording.emplace();
}

std::vector<TraceFrame> NextProcessing::stop_trace() {
    std::lock_guard lock(impl_->mutex);
    auto frames = std::exchange(impl_->recording, std::nullopt);
    return frames ? std::move(*frames) : std::vector<TraceFrame>{};
}

std::vector<TraceFrame> NextProcessing::trace(double start, double end) const {
    std::vector<TraceFrame> out;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->recording) return out;
    std::copy_if(impl_->recording->begin(), impl_->recording->end(), std::back_inserter(out),
                 [&](const TraceFrame& frame) { return frame.time >= start && frame.time <= end; });
    return out;
}

std::size_t NextProcessing::trace_size() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->recording ? impl_->recording->size() : 0;
}

}  // namespace etvr
