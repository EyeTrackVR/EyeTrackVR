#include "trackers/leap.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "trackers/one_euro_filter.hpp"
#include "trackers/stats.hpp"

namespace etvr {
namespace {

const log::Logger logger("leap");

constexpr const char* kModelFile = "assets/models/pfld-sim.onnx";
constexpr int kInputSize = 112;
constexpr int kLidMetricVersion = 1;
// Points the tracker reads: two pairs of upper and lower lid, and the pupil
constexpr size_t kPupil = 6;
constexpr size_t kMinLandmarks = kPupil + 1;
constexpr double kNoOpenness = 0.8;  // while there is no usable calibration
constexpr double kPercentileRefreshS = 0.5;
constexpr size_t kMinPercentileSamples = 10;
constexpr double kErrorLogIntervalS = 5.0;

double random_start() {
    std::random_device seed;
    std::mt19937 generator(seed());
    return std::uniform_real_distribution<double>(0.0, 1.0)(generator);
}

OneEuroFilter lid_filter(double t) {
    OneEuroOptions options;
    options.min_cutoff = 0.0004;
    options.beta = 0.9;
    return OneEuroFilter({random_start()}, options, t);
}

double distance(const cv::Point2f& a, const cv::Point2f& b) {
    return std::hypot(static_cast<double>(a.x) - b.x, static_cast<double>(a.y) - b.y);
}

}  // namespace

// -- LeapLid --

LeapLid::LeapLid(ConfigStore& store, EyeId eye) : store_(store), eye_(eye), eye_name_(eye == EyeId::Left ? "Left" : "Right") {
    const ConfigPtr config = store.get();
    seen_request_seq_ = config->eye(eye).leap_calib_request_seq;
    max_samples_ = static_cast<size_t>(std::max(2000, config->settings.leap_calibration_duration * 130));
}

double LeapLid::openness(const Config& config, double distance, double now) {
    const CameraConfig& camera = config.eye(eye_);
    const Stored before{camera.leap_lid_metric_version, camera.leap_calibrated, camera.leap_calibration_percentile_90,
                        camera.leap_calibration_percentile_2};
    Stored stored = before;
    if (stored.metric_version != kLidMetricVersion) {
        window_start_.reset();
        stored.metric_version = kLidMetricVersion;
        stored.calibrated = false;
    }
    if (camera.leap_calib_request_seq != seen_request_seq_) {
        // User requested a fresh calibration from the settings UI
        seen_request_seq_ = camera.leap_calib_request_seq;
        window_start_.reset();
        stored.calibrated = false;
        stored.percentile_90 = stored.percentile_2 = 0;
        logger.info("{} eye LEAP lid calibration restart requested", eye_name_);
    }
    const bool calibrating = !stored.calibrated;
    if (calibrating) calibrate(stored, config.settings, distance, now);
    if (!(stored == before)) store_changes(stored, calibrating && stored.calibrated);

    if (stored.percentile_2 == 0) return kNoOpenness;
    return std::clamp(1.0 - (distance - stored.percentile_90) / stored.percentile_2, 0.0, 1.0);
}

void LeapLid::store_changes(const Stored& stored, bool save) {
    try {
        store_.edit(
            [&](Config& config) {
                CameraConfig& camera = config.eye(eye_);
                camera.leap_lid_metric_version = stored.metric_version;
                camera.leap_calibrated = stored.calibrated;
                camera.leap_calibration_percentile_90 = stored.percentile_90;
                camera.leap_calibration_percentile_2 = stored.percentile_2;
            },
            save);
    } catch (const std::exception&) {
        // The store logged that it could not save. The calibration still works until the app closes
    }
}

void LeapLid::calibrate(Stored& stored, const Settings& settings, double distance, double now) {
    const bool opened = !window_start_;
    if (opened) {
        window_start_ = now;
        samples_.clear();
        next_sample_ = 0;
        open_percentile_ = closed_percentile_ = 0.8;
    }
    if (samples_.size() < max_samples_) {
        samples_.push_back(distance);
    } else {
        samples_[next_sample_] = distance;
        next_sample_ = (next_sample_ + 1) % max_samples_;
    }

    const bool decision_due = now - *window_start_ >= settings.leap_calibration_duration;
    // The percentiles read the whole window, so they are refreshed at most twice a second
    if (opened || decision_due || now - last_refresh_ >= kPercentileRefreshS) {
        last_refresh_ = now;
        const bool enough = samples_.size() >= kMinPercentileSamples;
        open_percentile_ = enough ? percentile(samples_, 90) : 0.8;
        closed_percentile_ = enough ? percentile(samples_, 2) : 0.8;
        stored.percentile_90 = open_percentile_;
        stored.percentile_2 = closed_percentile_ - open_percentile_;
    }
    if (!decision_due) return;

    const double span = open_percentile_ - closed_percentile_;
    const double min_span = settings.leap_lid_min_calibration_span;
    if (span >= min_span) {
        stored.calibrated = true;
        logger.info("{} eye LEAP lid calibrated: samples={}, open_p90={:.4f}, closed_p2={:.4f}, span={:.4f}, min_span={:.4f}", eye_name_,
                    samples_.size(), open_percentile_, closed_percentile_, span, min_span);
    } else {
        window_start_.reset();
        stored.percentile_90 = 0;
        stored.percentile_2 = 0;
        logger.warning("{} eye LEAP lid calibration rejected: samples={}, open_p90={:.4f}, closed_p2={:.4f}, span={:.4f}, min_span={:.4f}",
                       eye_name_, samples_.size(), open_percentile_, closed_percentile_, span, min_span);
    }
}

// -- LeapTracker --

struct LeapTracker::Impl {
    Impl(ConfigStore& store, EyeId eye, OnnxSessionFactory factory_in, std::function<double()> clock_in)
        : factory(std::move(factory_in)),
          clock(std::move(clock_in)),
          lid(store, eye),
          filter(lid_filter(clock())),
          on_gpu(store.get()->settings.gui_use_gpu),
          session(factory(paths::resource(kModelFile), session_options(), on_gpu, "LEAP", logger)) {
        worker = std::thread([this] { work(); });
    }
    ~Impl() { stop(); }

    static OnnxOptions session_options() {
        OnnxOptions options;
        options.mem_pattern = false;
        return options;
    }

    void stop() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            has_landmarks = false;
        }
        cv_changed.notify_one();
        if (worker.joinable()) worker.join();
    }

    // -- worker thread --

    void work() {
        log::set_thread_name("LEAP 0");
        cv::Mat frame;
        std::vector<float> input(kInputSize * kInputSize);
        const TensorView view{TensorType::Float32, input.data(), {1, 1, kInputSize, kInputSize}};
        std::vector<Tensor> outputs;
        std::vector<cv::Point2f> points;
        double last_error_log = -1e9;
        while (true) {
            bool use_gpu = false;
            {
                std::unique_lock lock(mutex);
                cv_changed.wait(lock, [this] { return stopping || has_frame; });
                if (stopping) return;
                std::swap(frame, pending_frame);
                use_gpu = pending_use_gpu;
                has_frame = false;
            }
            // A failed inference must not end the worker
            try {
                const uint8_t* pixels = frame.ptr<uint8_t>();
                for (size_t i = 0; i < input.size(); ++i) input[i] = static_cast<float>(pixels[i]) * (1.0f / 255.0f);
                session_for(use_gpu).run(view, outputs);
                read_landmarks(outputs, points);
            } catch (const std::exception& e) {
                if (const double now = now_s(); now - last_error_log >= kErrorLogIntervalS) {
                    last_error_log = now;
                    logger.error("LEAP inference failed; skipping frame: {}", e.what());
                }
                continue;
            }
            std::lock_guard lock(mutex);
            if (stopping) return;
            std::swap(points, landmarks);
            has_landmarks = true;
        }
    }

    OnnxSession& session_for(bool use_gpu) {
        if (use_gpu != on_gpu) {
            on_gpu = use_gpu;
            try {
                session = factory(paths::resource(kModelFile), session_options(), use_gpu, "LEAP", logger);
            } catch (const std::exception& e) {
                logger.warning("LEAP {} session unavailable ({}); keeping the other one.", use_gpu ? "GPU" : "CPU", e.what());
            }
        }
        return *session;
    }

    static void read_landmarks(const std::vector<Tensor>& outputs, std::vector<cv::Point2f>& points) {
        if (outputs.empty() || outputs[0].data.size() < kMinLandmarks * 2) throw std::runtime_error("unexpected model output");
        const std::vector<float>& values = outputs[0].data;
        points.resize(values.size() / 2);
        for (size_t i = 0; i < points.size(); ++i) {
            points[i] = {values[i * 2], values[i * 2 + 1]};
            if (!std::isfinite(points[i].x) || !std::isfinite(points[i].y)) throw std::runtime_error("the model gave no position");
        }
    }

    // -- tracking thread --

    LeapFrame run(const Config& config, const cv::Mat& gray, const cv::Mat& clean) {
        cv::resize(clean, resized, {kInputSize, kInputSize});
        bool fresh = false;
        {
            std::lock_guard lock(mutex);
            if (!stopping) {
                // A frame the worker has not taken yet is replaced: the newest one is the one worth tracking
                std::swap(resized, pending_frame);
                pending_use_gpu = config.settings.gui_use_gpu;
                has_frame = true;
            }
            fresh = std::exchange(has_landmarks, false);
            if (fresh) std::swap(points, landmarks);
        }
        cv_changed.notify_one();
        if (!fresh) return {gray, last_result};

        const float width = static_cast<float>(clean.cols);
        const float height = static_cast<float>(clean.rows);
        cv::Mat preview = gray.clone();
        for (const cv::Point2f& point : points) {
            const cv::Point centre(static_cast<int>(point.x * width), static_cast<int>(point.y * height));
            cv::circle(preview, centre, 3, cv::Scalar(255), cv::FILLED);
            cv::circle(preview, centre, 1, cv::Scalar(0), cv::FILLED);
        }

        const double now = clock();
        const double between_lids = (distance(points[1], points[3]) + distance(points[2], points[4])) / 2;
        double openness = lid.openness(config, between_lids, now);
        filter.filter({&openness, 1}, now);
        last_result = LeapResult{points[kPupil].x * width, points[kPupil].y * height, openness};
        return {preview, last_result};
    }

    const OnnxSessionFactory factory;
    const std::function<double()> clock;

    // Tracking thread
    LeapLid lid;
    OneEuroFilter filter;
    std::optional<LeapResult> last_result;
    cv::Mat resized;
    std::vector<cv::Point2f> points;

    // Worker thread
    bool on_gpu;  // what the session was asked for: the CPU may still have it
    std::unique_ptr<OnnxSession> session;

    // Both. The buffers are swapped, never copied
    std::mutex mutex;
    std::condition_variable cv_changed;
    bool stopping = false;
    bool has_frame = false;
    bool pending_use_gpu = false;
    cv::Mat pending_frame;
    bool has_landmarks = false;
    std::vector<cv::Point2f> landmarks;

    std::thread worker;
};

LeapTracker::LeapTracker(ConfigStore& store, EyeId eye, OnnxSessionFactory factory, std::function<double()> clock)
    : impl_(std::make_unique<Impl>(store, eye, std::move(factory), std::move(clock))) {}

LeapTracker::~LeapTracker() = default;

LeapFrame LeapTracker::run(const Config& config, const cv::Mat& gray, const cv::Mat& clean) { return impl_->run(config, gray, clean); }

void LeapTracker::stop() { impl_->stop(); }

}  // namespace etvr
