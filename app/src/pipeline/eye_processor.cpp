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
#include "trackers/leap.hpp"
#include "trackers/osc_calibrate_filter.hpp"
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

// ---- One eye

struct EyeProcessor::Impl {
    Impl(EyeProcessor& owner, EyeId eye, ConfigStore& store, std::shared_ptr<FrameQueue> frames, OscQueue& osc, EyeProcessorDeps deps)
        : eye(eye), store(store), frames(std::move(frames)), osc(osc), deps(std::move(deps)),
          next(eye, store, this->deps.next, this->deps.clock),
          classic(eye, store, center_overlay(owner), this->deps.clock) {}

    std::function<void()> center_overlay(EyeProcessor& owner) const {
        if (!deps.center_overlay) return {};
        return [show = deps.center_overlay, &owner] { show(owner); };
    }

    bool waiting_for_crop(const Config& config) const {
        const auto& camera = config.eye(eye);
        const bool automatic = config.settings.gui_setup_mode == "bigscreen" && !camera.bigscreen_auto_crop_frame;
        return !automatic && roi_of(camera).empty();
    }

    // ---- The loop

    void loop(const Event& cancelled) {
        const Event::Watch stopped(&cancelled, [this] { frames->wake(); });
        TrackingLimit limit;
        std::optional<double> error_logged;
        while (!cancelled.is_set()) {
            const ConfigPtr config = store.get();
            const bool next_runs = next_selected(config->settings);
            if (!next_runs && waiting_for_crop(*config)) {
                cancelled.wait_for(kPollS);  // until the user draws it
                continue;
            }
            std::optional<CameraFrame> frame = frames->pop_for(kPollS);
            if (!frame || cancelled.is_set()) continue;
            take_newer(frame);
            if (models_paused_for_recording().is_set()) continue;

            const int max_hz = config->settings.gui_max_tracking_speed;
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
        if (!next_tracks && (is_quest_source(config->eye(eye).capture_source) || waiting_for_crop(*config))) return;
        {
            std::lock_guard lock(output_mutex);
            raw_frame = frame.image;
        }
        if (next_tracks) {
            next.prepare(config->settings);
            leap.reset();
            track_next(frame, *config);
        } else {
            if (set_bigscreen_roi(*config, frame.image.size())) config = store.get();
            const cv::Mat image = cropper.crop(frame.image, config->eye(eye));
            if (image.empty()) return;
            cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
            next.unload();
            if (!leap) leap = std::make_unique<LeapTracker>(store, eye, deps.onnx, deps.clock);
            track_leap(*config);
        }
        send(frame, *config, next_tracks);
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

    void track_leap(const Config& config) {
        const LeapFrame frame = leap->run(config, gray);
        shown = frame.preview;
        algorithm = EyeInfoOrigin::Leap;
        if (!frame.result) return;  // the first inference is still running
        runtime_state::set_value(raw_lid_key, frame.result->lid);
        openness = remap_lid_openness(frame.result->lid, lid_thresholds_for_eye(config.settings, eye));
        const ClassicGaze gaze = classic.update(config, cv::Point2d(frame.result->x, frame.result->y));
        out = {gaze.x, gaze.y};
        velocity = 0;
        if (gaze.dfr) dfr = gaze.dfr;
    }

    void track_next(const CameraFrame& frame, const Config& config) {
        const auto outputs = next.infer(frame.image, frame.capture_ts, config);
        if (!outputs) return;
        const NextEyeState state = next.apply(*outputs, config);
        velocity = std::hypot(state.x - out.x, state.y - out.y);
        out = {state.x, state.y};
        dfr = cv::Point2d(state.dfr_x, state.dfr_y);
        openness = state.openness;
        squeeze = state.squeeze;
        eyebrow = state.eyebrow;
        next_pupil = state.pupil;
        algorithm = EyeInfoOrigin::Next;
        osc.push_latest(EyebrowMessage{eye, state.eyebrow});
    }

    void send(const CameraFrame& frame, const Config& config, bool next_tracks) {
        const Settings& settings = config.settings;
        y_history.push_back(out.y);
        if (y_history.size() > kYHistory) y_history.pop_front();
        // LEAP's Y jumps when the lid covers the pupil: hold it through a blink
        if (!next_tracks && std::abs(openness - last_openness) >= kBlinkStep)
            out.y = std::accumulate(y_history.begin(), y_history.end(), 0.0) / static_cast<double>(y_history.size());
        last_openness = openness;

        EyeInfo info;
        info.info_type = algorithm;
        info.x = scale_gaze(out.x, settings.gui_gaze_scale_x);
        info.y = scale_gaze(out.y, settings.gui_gaze_scale_y);
        if (next_tracks && next_pupil) info.pupil_dilation = *next_pupil;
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
        if (next_tracks) cv::cvtColor(next.picture(frame.image, config), gray, cv::COLOR_BGR2GRAY);
        EyePreview made{{}, info};
        resize_area(next_tracks ? gray : shown, made.picture, {kPreviewSize, kPreviewSize});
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
    RoiCropper cropper;
    std::unique_ptr<LeapTracker> leap;
    TrackingMetrics metrics;
    cv::Mat gray;
    cv::Mat shown;  // LEAP's preview with landmarks
    // The last tracker's results. A frame without a result repeats them
    EyeInfoOrigin algorithm = EyeInfoOrigin::Pending;
    cv::Point2d out;
    std::optional<cv::Point2d> dfr;
    double velocity = 0.0;
    double openness = 0.9;
    double last_openness = 0.7;
    double squeeze = 0.0;
    double eyebrow = std::numeric_limits<double>::quiet_NaN();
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
