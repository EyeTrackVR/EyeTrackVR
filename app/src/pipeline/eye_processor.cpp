#include "pipeline/eye_processor.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <numeric>

#include <opencv2/imgproc.hpp>

#include "camera/frame_eye.hpp"
#include "camera/quest_link.hpp"
#include "core/log.hpp"
#include "core/runtime_state.hpp"
#include "pipeline/roi_crop.hpp"
#include "trackers/ahsf.hpp"
#include "trackers/daddy.hpp"
#include "trackers/ellipse_based_pupil_dilation.hpp"
#include "trackers/leap.hpp"
#include "trackers/osc_calibrate_filter.hpp"
#include "trackers/ransac.hpp"
#include "trackers/shrink.hpp"

namespace etvr {
namespace {

const log::Logger logger("eye_processor");

constexpr double kPollS = 0.1;  // how late the loop may notice a changed setting
constexpr double kPreviewIntervalS = 1.0 / 60.0;
constexpr double kLogEveryS = 5.0;
constexpr double kMaxLatencyMs = 10'000.0;  // more is a clock gone wrong, or the first frame after a stall
constexpr double kDefaultOpenness = 0.8;    // for a frame whose tracker gives no eyelid
constexpr double kBlinkStep = 0.18;
constexpr std::size_t kYHistory = 100;

}  // namespace

// ---- Which trackers run

std::vector<Tracker> enabled_trackers(const Settings& settings) {
    std::vector<Tracker> out;
    if (settings.gui_AHRAC) out.push_back(Tracker::Ahrac);
    if (settings.gui_DADDY) out.push_back(Tracker::Daddy);
    if (next_selected(settings)) out.push_back(Tracker::Next);
    if (settings.gui_LEAP) out.push_back(Tracker::Leap);
    if (settings.gui_RANSAC3D) out.push_back(Tracker::Ransac3d);
    return out;
}

std::string_view tracker_name(const Settings& settings) {
    if (next_selected(settings)) return "NEXT";
    if (settings.gui_LEAP) return "LEAP";
    if (settings.gui_DADDY) return "DADDY";
    if (settings.gui_AHRAC) return "AHRAC";
    if (settings.gui_RANSAC3D) return "RANSAC3D";
    return "NEXT";
}

bool TrackerChain::run(const std::vector<Tracker>& enabled, const std::function<Outcome(Tracker)>& track) {
    if (first_ >= enabled.size()) first_ = 0;
    for (std::size_t tries = 0; tries < enabled.size(); ++tries) {
        const Outcome outcome = track(enabled[first_]);
        if (outcome == Outcome::Done) return true;
        if (outcome == Outcome::DoneRestart) {
            first_ = 0;
            return true;
        }
        first_ = (first_ + 1) % enabled.size();
    }
    first_ = 0;
    return false;
}

// ---- Numbers

void TrackingMetrics::record(double now, std::optional<double> capture_ts) {
    const double oldest = now - kWindowS;
    times_.push_back(now);
    while (times_.front() < oldest) times_.pop_front();
    if (const double span = times_.back() - times_.front(); span > 0) fps_ = static_cast<double>(times_.size() - 1) / span;

    if (!capture_ts) return;
    if (const double ms = (now - *capture_ts) * 1000.0; ms >= 0.0 && ms < kMaxLatencyMs) latencies_.emplace_back(now, ms);
    while (!latencies_.empty() && latencies_.front().first < oldest) latencies_.pop_front();
    if (latencies_.empty()) return;
    double sum = 0.0;
    for (const auto& [when, ms] : latencies_) sum += ms;
    latency_ms_ = sum / static_cast<double>(latencies_.size());
}

double scale_gaze(double value, double scale) { return std::clamp(value * scale, -1.0, 1.0); }

cv::Size2d dilation_axes(EyeInfoOrigin tracker, cv::Size2d measured, double radius) {
    const bool measures = tracker == EyeInfoOrigin::Ransac || tracker == EyeInfoOrigin::Hsrac;
    if (measures && measured.width > 1e-3 && measured.height > 1e-3) return measured;
    radius = std::abs(radius);
    const double diameter = 2.0 * (radius >= 1.0 ? radius : 10.0);
    return {diameter, diameter};
}

std::optional<TrackingLimit::Early> TrackingLimit::early(double now, int max_hz, bool spaced) {
    if (max_hz <= 0) return std::nullopt;
    const double interval = 1.0 / max_hz, open = due_ + (1.0 - kEarly) * interval;
    const double apart = spaced && now < last_ + kTogether * interval ? last_ + interval : kNever;
    const double start = std::max(open, apart);
    if (now >= start) return std::nullopt;
    const bool patient = now < open && now >= no_patience_until_;
    if (!patient) planned_ = start;
    return Early{start - now, patient ? kPatience * interval : 0.0};
}

void TrackingLimit::track(double now, int max_hz) {
    const double interval = max_hz > 0 ? 1.0 / max_hz : 0.0;
    due_ = std::max(due_ + interval, now - kCredit * interval);
    last_ = std::min(now, std::exchange(planned_, -kNever));
}

int dilation_filter_samples(double fps, double calibration_duration_s) {
    const double rate = fps > 0 ? fps : 60.0;
    return std::max(30, static_cast<int>(std::nearbyint(std::max(1.0, calibration_duration_s) * rate)));
}

// ---- One eye

struct EyeProcessor::Impl {
    Impl(EyeProcessor& owner, EyeId eye, ConfigStore& store, std::shared_ptr<FrameQueue> frames, OscQueue& osc, EyeProcessorDeps deps)
        : eye(eye), store(store), frames(std::move(frames)), osc(osc), deps(std::move(deps)),
          next(eye, store, this->deps.next, this->deps.clock),
          classic(eye, store, center_overlay(owner), EyeFalloff::shared(), this->deps.clock),
          dilation(eye, store.file().parent_path(), {}, this->deps.clock) {}

    std::function<void()> center_overlay(EyeProcessor& owner) const {
        if (!deps.center_overlay) return {};
        return [show = deps.center_overlay, &owner] { show(owner); };
    }

    // ---- The loop

    void loop(const Event& cancelled) {
        const Event::Watch stopped(&cancelled, [this] { frames->wake(); });
        TrackingLimit limit;
        std::optional<double> error_logged;
        while (!cancelled.is_set()) {
            const ConfigPtr config = store.get();
            if (!next_selected(config->settings) && roi_of(config->eye(eye)).empty()) {
                cancelled.wait_for(kPollS);  // until the user draws it
                continue;
            }
            std::optional<CameraFrame> frame = frames->pop_for(kPollS);
            if (!frame || cancelled.is_set()) continue;
            take_newer(frame);
            if (models_paused_for_recording().is_set()) continue;

            const int max_hz = config->settings.gui_max_tracking_speed;
            const bool next_runs = next_selected(config->settings) || next_lid_wanted(config->settings);
            if (const auto early = limit.early(deps.clock(), max_hz, next_runs)) {
                if (cancelled.wait_for(early->pause)) break;
                take_newer(frame);
                if (early->for_next > 0) {
                    if (auto next_one = frames->pop_for(early->for_next)) frame = std::move(next_one);
                    else limit.none_came(deps.clock());
                }
                if (cancelled.is_set()) break;
            }
            limit.track(deps.clock(), max_hz);
            try {
                process(std::move(*frame));
            } catch (const std::exception& e) {
                const double now = deps.clock();
                if (!error_logged || now - *error_logged >= kLogEveryS) {
                    error_logged = now;
                    logger.error("Tracking failed on a frame ({}); continuing: {}", static_cast<int>(eye), e.what());
                }
                cancelled.wait_for(0.01);
            }
        }
        logger.info("Exiting tracking thread");
    }

    void take_newer(std::optional<CameraFrame>& frame) {
        if (auto newer = frames->try_pop_newest()) frame = std::move(newer);
    }

    // ---- One frame

    void process(CameraFrame frame) {
        ConfigPtr config = store.get();
        const bool next_tracks = next_selected(config->settings);
        if (models_paused_for_recording().is_set()) return;
        if (!next_tracks && (is_quest_source(config->eye(eye).capture_source) || roi_of(config->eye(eye)).empty())) return;
        {
            std::lock_guard lock(output_mutex);
            raw_frame = frame.image;
        }
        if (!next_tracks && set_bigscreen_roi(*config, frame.image.size())) config = store.get();
        if (!track(frame, *config, next_tracks)) return;
        metrics.record(deps.clock(), frame.capture_ts);
        fps = metrics.fps();
        latency_ms = metrics.latency_ms();
    }

    // Until the user draws one, this eye's half. True when it changed the configuration
    bool set_bigscreen_roi(const Config& config, cv::Size frame) {
        if (config.settings.gui_setup_mode != "bigscreen" || config.eye(eye).bigscreen_auto_crop_frame) return false;
        store.edit([&](Config& change) {
            CameraConfig& camera = change.eye(eye);
            set_roi(camera, bigscreen_default_roi(frame, eye == EyeId::Left));
            camera.bigscreen_auto_crop_frame = {frame.width, frame.height};
        });
        store.save();
        return true;
    }

    // False when nothing was sent: the crop failed
    bool track(const CameraFrame& frame, const Config& config, bool next_tracks) {
        const Settings& settings = config.settings;
        const CameraConfig& camera = config.eye(eye);
        const std::vector<Tracker> enabled = enabled_trackers(settings);
        cv::Mat image = frame.image;
        if (!next_tracks) {
            dilation.change_roi(camera.rotation_angle, camera.roi_window_x, camera.roi_window_y);
            image = cropper.crop(frame.image, camera);
            if (image.empty()) return false;
        }
        // NEXT takes the colour picture, and its preview makes its own
        const bool next_alone = next_tracks && enabled.size() == 1;
        if (!next_alone) cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
        shown = gray;

        prepare(settings, next_tracks);
        chain.run(enabled, [&](Tracker tracker) { return track_with(tracker, frame, config); });
        send(frame, config, next_tracks, image.size());
        return true;
    }

    // Loads what the settings ask for, and frees the rest
    void prepare(const Settings& settings, bool next_tracks) {
        if (!settings.gui_DADDY) daddy.reset();
        else if (!daddy) daddy = std::make_unique<DaddyTracker>(deps.onnx, deps.clock, settings.gui_use_gpu);
        else daddy->use_gpu(settings.gui_use_gpu);
        if (next_tracks || next_lid_wanted(settings)) next.prepare(settings);
        else next.unload();
        if (!settings.gui_LEAP) leap.reset();
        else if (!leap) leap = std::make_unique<LeapTracker>(store, eye, deps.onnx, deps.clock);
    }

    TrackerChain::Outcome track_with(Tracker tracker, const CameraFrame& frame, const Config& config) {
        using Outcome = TrackerChain::Outcome;
        const Settings& settings = config.settings;
        switch (tracker) {
            case Tracker::Ahrac: {
                const HaarDetection found = detect_pupil_haar(gray);
                shown = found.preview;
                radius = found.radius;
                const RansacResult fit = ransac.track_around(gray, shown, {found.x, found.y}, radius, settings.gui_thresh_add);
                use_fit(fit, config);
                algorithm = EyeInfoOrigin::Hsrac;
                return fit.ok ? Outcome::DoneRestart : Outcome::Failed;
            }
            case Tracker::Daddy:
                use_pupil(daddy->run(gray), config);
                algorithm = EyeInfoOrigin::Daddy;
                return Outcome::Done;
            case Tracker::Next: track_next(frame, config); return Outcome::Done;
            case Tracker::Leap: {
                const LeapFrame out = leap->run(config, gray, gray);
                shown = out.preview;
                algorithm = EyeInfoOrigin::Leap;
                if (!out.result) return Outcome::Done;  // the first inference is still running
                runtime_state::set_value(raw_lid_key, out.result->lid);
                openness = remap_lid_openness(out.result->lid, lid_thresholds_for_eye(settings, eye));
                use_pupil({out.result->x, out.result->y}, config);
                return Outcome::Done;
            }
            case Tracker::Ransac3d: {
                const RansacResult fit = ransac.track(gray, gray, raw, settings.gui_thresh_add);
                use_fit(fit, config);
                algorithm = EyeInfoOrigin::Ransac;
                return fit.ok ? Outcome::DoneRestart : Outcome::Failed;
            }
        }
        return Outcome::Failed;
    }

    void use_fit(const RansacResult& fit, const Config& config) {
        axes = {fit.width, fit.height};
        use_pupil({fit.x, fit.y}, config);
    }

    // A pupil centre in pixels becomes the calibrated gaze
    void use_pupil(cv::Point2d pupil, const Config& config) {
        raw = pupil;
        const ClassicGaze gaze = classic.update(config, pupil, openness);
        out = {gaze.x, gaze.y};
        velocity = gaze.velocity;
        if (gaze.dfr) dfr = gaze.dfr;
    }

    void track_next(const CameraFrame& frame, const Config& config) {
        const auto outputs = next.infer(frame.image, frame.capture_ts, config);
        if (!outputs) return;
        const NextEyeState state = next.apply(*outputs, config);
        velocity = std::hypot(state.x - out.x, state.y - out.y);
        out = {state.x, state.y};
        raw = {state.raw_x, state.raw_y};
        dfr = cv::Point2d(state.dfr_x, state.dfr_y);
        openness = state.openness;
        squeeze = state.squeeze;
        eyebrow = state.eyebrow;
        next_pupil = state.pupil;
        algorithm = EyeInfoOrigin::Next;
        osc.push_latest(EyebrowMessage{eye, state.eyebrow});
    }

    double pupil_dilation(const CameraFrame& frame, const Settings& settings, bool next_tracks, cv::Size picture) {
        if (next_tracks && next_pupil) return *next_pupil;
        if (!settings.gui_pupil_dilation) return 0.5;
        const cv::Size2d size = dilation_axes(algorithm, axes, radius);
        const int samples = dilation_filter_samples(frame.fps, settings.calibration_duration);
        return dilation.intense(size.width, size.height, raw.x, raw.y, picture, samples, settings.ibo_average_output_samples);
    }

    void send(const CameraFrame& frame, const Config& config, bool next_tracks, cv::Size picture) {
        const Settings& settings = config.settings;
        if (next_lid_wanted(settings)) {
            if (const auto lid = next.lid(frame.image, frame.capture_ts, config)) openness = *lid;
        }
        y_history.push_back(out.y);
        if (y_history.size() > kYHistory) y_history.pop_front();
        // The pupil trackers' Y jumps when the lid covers the pupil: hold it through a blink
        if (!next_tracks && std::abs(openness - last_openness) >= kBlinkStep)
            out.y = std::accumulate(y_history.begin(), y_history.end(), 0.0) / static_cast<double>(y_history.size());
        last_openness = openness;

        EyeInfo info;
        info.info_type = algorithm;
        info.x = scale_gaze(out.x, settings.gui_gaze_scale_x);
        info.y = scale_gaze(out.y, settings.gui_gaze_scale_y);
        info.pupil_dilation = pupil_dilation(frame, settings, next_tracks, picture);
        info.blink = openness;
        info.avg_velocity = velocity;
        if (next_tracks) info.eyebrow = eyebrow;
        info.squeeze = squeeze;
        const EyeInfo seen = info;
        info.capture_ts = frame.capture_ts;
        if (dfr) {
            info.dfr_x = dfr->x;
            info.dfr_y = dfr->y;
        }
        osc.push_latest(EyeInfoMessage{eye, info});
        openness = kDefaultOpenness;
        offer_preview(frame, config, next_tracks, seen);  // after the output: it takes time
    }

    void offer_preview(const CameraFrame& frame, const Config& config, bool next_tracks, const EyeInfo& info) {
        {
            std::lock_guard lock(output_mutex);
            if (preview) return;
        }
        const double now = deps.clock();
        if (preview_at && now - *preview_at < kPreviewIntervalS) return;
        preview_at = now;
        cv::Mat source = shown;
        if (next_tracks) cv::cvtColor(next.picture(frame.image, config), source, cv::COLOR_BGR2GRAY);
        EyePreview made{{}, info};
        resize_area(source, made.picture, {kPreviewSize, kPreviewSize});
        std::lock_guard lock(output_mutex);
        preview = std::move(made);
    }

    const EyeId eye;
    ConfigStore& store;
    const std::shared_ptr<FrameQueue> frames;
    OscQueue& osc;
    const EyeProcessorDeps deps;
    const std::string raw_lid_key = "raw_lid_" + std::to_string(static_cast<int>(eye));

    NextProcessing next;
    ClassicCalibration classic;

    // Tracking thread only
    EllipseBasedPupilDilation dilation;
    RoiCropper cropper;
    TrackerChain chain;
    RansacTracker ransac;
    std::unique_ptr<DaddyTracker> daddy;
    std::unique_ptr<LeapTracker> leap;
    TrackingMetrics metrics;
    cv::Mat gray;   // what the classic trackers get
    cv::Mat shown;  // the same with their drawings
    // The last tracker's results. A frame without a result repeats them
    EyeInfoOrigin algorithm = EyeInfoOrigin::Hsrac;
    cv::Point2d raw;  // pupil in pixels, or NEXT's gaze before the recenter
    cv::Point2d out;
    std::optional<cv::Point2d> dfr;
    double velocity = 0.0;
    double openness = 0.9;
    double last_openness = 0.7;
    double squeeze = 0.0;
    double eyebrow = std::numeric_limits<double>::quiet_NaN();
    double radius = 10.0;
    cv::Size2d axes;
    std::optional<double> next_pupil;
    std::deque<double> y_history;
    std::optional<double> preview_at;

    std::atomic<double> fps = 0.0;
    std::atomic<double> latency_ms = 0.0;
    mutable std::mutex output_mutex;  // the two below
    std::optional<EyePreview> preview;
    cv::Mat raw_frame;
};

EyeProcessor::EyeProcessor(EyeId eye, ConfigStore& store, std::shared_ptr<FrameQueue> frames, OscQueue& osc, EyeProcessorDeps deps)
    : impl_(std::make_unique<Impl>(*this, eye, store, std::move(frames), osc, std::move(deps))) {}
EyeProcessor::~EyeProcessor() = default;

void EyeProcessor::run(const Event& cancelled) {
    impl_->loop(cancelled);
    impl_->next.end_frames();
    impl_->leap.reset();
}

void EyeProcessor::process(CameraFrame frame) { impl_->process(std::move(frame)); }

double EyeProcessor::output_fps() const { return impl_->fps; }
double EyeProcessor::output_latency_ms() const { return impl_->latency_ms; }

std::optional<EyePreview> EyeProcessor::take_preview() {
    std::lock_guard lock(impl_->output_mutex);
    return std::exchange(impl_->preview, std::nullopt);
}

cv::Mat EyeProcessor::raw_frame() const {
    std::lock_guard lock(impl_->output_mutex);
    return impl_->raw_frame;
}

void EyeProcessor::start_calibration() { impl_->classic.start_run(); }
bool EyeProcessor::calibration_running() const { return impl_->classic.run_active(); }
bool EyeProcessor::ellipse_sampling() const { return impl_->classic.collecting(); }

EyeId EyeProcessor::eye_id() const { return impl_->eye; }
bool EyeProcessor::next_active() const { return next_selected(impl_->store.get()->settings); }

smartcal::Calibration EyeProcessor::smart_calibration() const { return impl_->next.smart_calibration(); }
void EyeProcessor::set_gaze_fit(const smartcal::Transform& fit) { impl_->next.set_gaze_fit(fit); }
void EyeProcessor::set_lid_neutral(double lid) { impl_->next.set_lid_neutral(lid); }
void EyeProcessor::set_brow_neutral(double brow) { impl_->next.set_brow_neutral(brow); }
void EyeProcessor::clear_smart_calibration() { impl_->next.clear_smart_calibration(); }

void EyeProcessor::start_trace() { impl_->next.start_trace(); }
std::vector<TraceFrame> EyeProcessor::stop_trace() { return impl_->next.stop_trace(); }
std::vector<TraceFrame> EyeProcessor::trace(double start, double end) const { return impl_->next.trace(start, end); }
std::size_t EyeProcessor::trace_size() const { return impl_->next.trace_size(); }

void EyeProcessor::clear_ellipse_samples() { impl_->classic.clear_samples(); }
void EyeProcessor::set_ellipse_sampling(bool on) { impl_->classic.set_collecting(on); }
std::size_t EyeProcessor::ellipse_samples() const { return impl_->classic.sample_count(); }
bool EyeProcessor::fit_ellipse(double scale_sideways, double scale_vertical) {
    return impl_->classic.fit_and_save(scale_sideways, scale_vertical);
}
void EyeProcessor::stop_calibration() { impl_->classic.cancel_run(); }

}  // namespace etvr
