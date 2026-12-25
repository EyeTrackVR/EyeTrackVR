#include "next/next_stereo_model.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "next/next_input.hpp"
#include "platform/os.hpp"
#include "trackers/one_euro_filter.hpp"
#include "trackers/shrink.hpp"

namespace etvr {
namespace {

const log::Logger logger("next_stereo_model");

constexpr size_t kBrowMedianWindow = 5;
constexpr size_t kGazeMedianWindow = 3;

constexpr std::array<float, 6> kExpressionFilterMul = {1.0f, 10.0f, 5.0f, 1.0f, 10.0f, 5.0f};  // brow, lid, squeeze of each eye
constexpr float kGazeFilterMul = 0.1f;
// The gaze for foveated rendering has its own filter values, whatever the settings are
constexpr float kDfrCutoff = 0.009486f, kDfrBeta = 2.2875f;
constexpr double kDefaultCutoff = 0.003162;
constexpr double kTanGazeUnit = 0.5774;  // tangent for what the other models call 1

constexpr double kSyncWindowS = 0.035;
constexpr double kStaleAfterS = 0.25;
constexpr double kStableMotion = 0.012;
constexpr int kMotionSize = 48;
constexpr double kPeerActiveS = 1.0;

constexpr OneEuroOptions kFilterOptions{1.0, 0.0, 1.0, kNextFilterStepS};

// Left, right
using EyePair = std::array<bool, 2>;
size_t side(EyeId eye) { return eye == EyeId::Left ? 0 : 1; }

struct Frame {
    double ts = 0.0;
    cv::Mat bgr;
    cv::Mat small;  // at the model's size
    // Made when needed, in the inference lock
    cv::Mat thumb;
    std::optional<double> motion;  // against the frame before
    // Of a model that runs in parts. Made once, in Core::encode_mutex
    NextFeaturesPtr features;
};
using FramePtr = std::shared_ptr<Frame>;

const cv::Mat& thumb(Frame& frame) {
    if (frame.thumb.empty()) {
        cv::Mat small;
        resize_area(frame.bgr, small, {kMotionSize, kMotionSize});
        cv::cvtColor(small, frame.thumb, cv::COLOR_BGR2GRAY);
    }
    return frame.thumb;
}

double motion(const std::vector<FramePtr>& history) {
    if (history.size() < 2) return 0.0;
    Frame& newest = *history.back();
    if (!newest.motion) {
        newest.motion = cv::norm(thumb(newest), thumb(*history[history.size() - 2]), cv::NORM_L1) / (kMotionSize * kMotionSize) / 255.0;
    }
    return *newest.motion;
}

NextEyeOutput eye_output(const std::array<float, 8>& result, EyeId eye) {
    const size_t base = eye == EyeId::Left ? 0 : 3;
    return {result[6], result[7], result[base], result[base + 1], result[base + 2]};
}

// How the gaze smoother follows the smoothing setting. tangents: the model's gaze_space is "tan"
SnapBand smoother_gaze_band(double base_cutoff, bool tangents) {
    const double scale = base_cutoff > 0 ? std::clamp(std::pow(kDefaultCutoff / base_cutoff, 0.3), 0.2, 5.0) : 1.0;
    const double unit = tangents ? kTanGazeUnit : 1.0;
    return {kGazeBand.tau * scale, kGazeBand.d0 * scale * unit, kGazeBand.d1 * scale * unit};
}

}  // namespace

// ---- StereoNextFilter ----

struct StereoNextFilter::Impl {
    Impl(bool tangents_, double now, float gaze_y_sign)
        : tangents(tangents_),
          y_sign(gaze_y_sign),
          filter(std::vector<double>(8, 0.0), kFilterOptions, now),
          eye_filter(std::vector<double>(4, 0.0), kFilterOptions, now) {
        for (size_t i = 6; i < 8; ++i) {
            filter.min_cutoff()[i] = kDfrCutoff * kGazeFilterMul;
            filter.beta()[i] = kDfrBeta * kGazeFilterMul;
        }
        eye_filter.set_params(kDfrCutoff * kGazeFilterMul, kDfrBeta * kGazeFilterMul);
    }

    void filter_eye_gaze(SharedPass& pass, const EyeGaze& raw, EyesValid valid, double lid_left, double lid_right, double now) {
        const EyeGaze gaze = per_eye.update(raw, valid, lid_left, lid_right, now);
        pass.raw_eye_gaze = gaze;
        std::array<double, 4> dfr;
        for (size_t i = 0; i < 4; ++i) dfr[i] = static_cast<float>(eye_windows[i](gaze[i], now));
        eye_filter.filter(dfr, now);
        EyeGaze& slow = pass.dfr_eye_gaze.emplace();
        std::transform(dfr.begin(), dfr.end(), slow.begin(), [](double v) { return static_cast<float>(v); });

        const auto [left, right] = smoother.trust();
        const std::array<double, 2> trust{valid.left ? left : right, valid.right ? right : left};
        EyeGaze& smooth = pass.eye_gaze.emplace();
        for (size_t eye = 0; eye < 2; ++eye) {
            const cv::Vec2d value = eye_snaps[eye](now, {gaze[2 * eye], gaze[2 * eye + 1]}, smoother.dt(), trust[eye]);
            smooth[2 * eye] = static_cast<float>(value[0]);
            smooth[2 * eye + 1] = static_cast<float>(value[1]);
        }
    }

    const bool tangents;
    const float y_sign;
    OneEuroFilter filter, eye_filter;
    std::array<TimedMedian, 2> brow_windows{TimedMedian(kBrowMedianWindow), TimedMedian(kBrowMedianWindow)};
    std::array<TimedMedian, 2> gaze_windows{TimedMedian(kGazeMedianWindow), TimedMedian(kGazeMedianWindow)};
    std::array<TimedMedian, 4> eye_windows{TimedMedian(kGazeMedianWindow), TimedMedian(kGazeMedianWindow), TimedMedian(kGazeMedianWindow),
                                           TimedMedian(kGazeMedianWindow)};
    Smoother smoother;
    std::array<Snap, 2> eye_snaps{Snap(kGazeBand, kGazeLead), Snap(kGazeBand, kGazeLead)};
    PerEyeGaze per_eye;
    std::array<PupilFilter, 2> pupils;
    std::array<std::optional<std::array<float, 3>>, 2> last_expression;
};

StereoNextFilter::StereoNextFilter(bool tangents, double now, double gaze_y_sign)
    : impl_(std::make_unique<Impl>(tangents, now, static_cast<float>(gaze_y_sign))) {}

StereoNextFilter::~StereoNextFilter() = default;

SharedPass StereoNextFilter::process(const NextOutputs& outputs, EyesValid valid, double base_cutoff, double base_beta, double now) {
    if (outputs.values.size() != 8 && outputs.values.size() != 12) throw std::runtime_error("The shared NEXT model gives 8 or 12 outputs");
    Impl& s = *impl_;
    const EyePair usable{valid.left, valid.right};
    SharedPass pass;
    pass.both_eyes = valid.left && valid.right;
    pass.ts = now;

    // As in Python, in float32
    for (size_t i = 0; i < kExpressionFilterMul.size(); ++i) {
        s.filter.min_cutoff()[i] = static_cast<float>(base_cutoff) * kExpressionFilterMul[i];
        s.filter.beta()[i] = static_cast<float>(base_beta) * kExpressionFilterMul[i];
    }
    const SnapBand band = smoother_gaze_band(base_cutoff, s.tangents);
    s.smoother.set_gaze_band(band);
    for (Snap& snap : s.eye_snaps) snap.set_band(band);

    std::array<float, 8> raw;
    std::copy_n(outputs.values.begin(), raw.size(), raw.begin());
    raw[7] *= s.y_sign;
    const std::array<float, 2> model_gaze{raw[6], raw[7]};
    pass.raw_gaze = cv::Point2d(model_gaze[0], model_gaze[1]);

    if (outputs.pupil) pass.pupil.emplace();
    for (size_t eye = 0; eye < 2; ++eye) {
        const auto own = raw.begin() + static_cast<std::ptrdiff_t>(3 * eye);
        if (outputs.pupil) (*pass.pupil)[eye] = s.pupils[eye]((*outputs.pupil)[eye], usable[eye] && own[1] >= kPupilLidHold, now);
        std::optional<std::array<float, 3>>& last = s.last_expression[eye];
        if (usable[eye]) {
            std::copy_n(own, 3, last.emplace().begin());
        } else if (last) {
            std::copy(last->begin(), last->end(), own);
        }
        *own = static_cast<float>(s.brow_windows[eye](*own, now));
    }
    for (size_t axis = 0; axis < 2; ++axis) raw[6 + axis] = static_cast<float>(s.gaze_windows[axis](raw[6 + axis], now));

    std::array<double, 8> filtered;
    std::copy(raw.begin(), raw.end(), filtered.begin());
    s.filter.filter(filtered, now);
    std::transform(filtered.begin(), filtered.end(), pass.result.begin(), [](double v) { return static_cast<float>(v); });
    pass.dfr_gaze = cv::Point2d(pass.result[6], pass.result[7]);

    std::optional<EyeGaze> eyes;
    if (outputs.values.size() >= 12) {
        const auto& v = outputs.values;
        eyes = EyeGaze{v[8], v[9] * s.y_sign, v[10], v[11] * s.y_sign};
    }
    std::array<double, 12> vec{};
    std::copy_n(raw.begin(), 6, vec.begin());
    std::copy(model_gaze.begin(), model_gaze.end(), vec.begin() + 6);
    for (size_t i = 0; i < 4; ++i) vec[8 + i] = eyes ? (*eyes)[i] : model_gaze[i % 2];
    const std::array<float, 12> smooth = s.smoother(now, vec, valid.left, valid.right, true);
    pass.result[6] = smooth[6];
    pass.result[7] = smooth[7];
    if (eyes) s.filter_eye_gaze(pass, *eyes, valid, raw[1], raw[4], now);
    return pass;
}

// ---- StereoNextCoordinator ----

struct StereoNextCoordinator::Core {
    Core(NextSession next_session, Options next_options)
        : session(std::move(next_session)),
          options(std::move(next_options)),
          input(inputs(session)),
          filter(session.info().gaze_space == "tan", options.clock()),
          refinement(std::make_shared<NextRefinement>(paths::to_utf8(paths::from_utf8(session.info().path).filename()),
                                                      session.info().feat_dim, session.info().tap_shape)),
          coupler(std::make_shared<NextExpressionCoupler>()) {}

    // The large part of the model, for one picture. The eye's own thread does this before it waits for infer_mutex, so the
    // two eyes work side by side. An empty frame is a black picture
    NextFeaturesPtr features(size_t eye, Frame* frame) {
        std::lock_guard lock(encode_mutex[eye]);
        NextFeaturesPtr& made = frame ? frame->features : black[eye];
        if (!made) {
            input[eye].set(0, frame ? frame->small : cv::Mat());
            made = session.encode(eye, input[eye].tensor());
        }
        return made;
    }

    NextSession session;
    const Options options;
    std::mutex infer_mutex;  // the session, input, filter and State::snapshot. Taken before a State::mutex
    // Of the whole model, or one per eye for a model in parts
    std::vector<NextInput> input;
    std::array<std::mutex, 2> encode_mutex;  // the input of one eye; may be taken in infer_mutex
    std::array<NextFeaturesPtr, 2> black;
    StereoNextFilter filter;
    double last_pass_s = 0.0;  // now_s() at the end of the last pass, in infer_mutex
    const std::shared_ptr<NextRefinement> refinement;
    const std::shared_ptr<NextExpressionCoupler> coupler;

private:
    static std::vector<NextInput> inputs(const NextSession& session) {
        NextModelInfo info = session.info();
        if (session.in_parts()) info.input_channels = 3;
        std::vector<NextInput> made;
        for (int i = 0; i < (session.in_parts() ? 2 : 1); ++i) made.emplace_back(info);  // no copies: those would share pixels
        return made;
    }
};

struct StereoNextCoordinator::State {
    using Versions = std::array<int64_t, 2>;

    mutable std::mutex mutex;
    std::condition_variable submitted;
    bool paired = false;
    size_t keep = 1;                             // frames per eye
    std::array<std::deque<FramePtr>, 2> history;  // left, right; the newest last
    Versions versions{0, 0};                     // counts what each eye submitted
    // Of the newest pass
    SharedPassPtr pass;
    Versions pass_versions{0, 0};
    std::array<std::optional<double>, 2> pass_ts;  // the frame it used of each eye
    std::string mode = "none";
    std::array<SharedPassPtr, 2> served;

    std::array<std::vector<FramePtr>, 2> snapshot;  // the frames of the pass being made

    // Whether the newest pass already used all this eye has
    bool covers(size_t eye) const {
        if (!pass) return false;
        return pass_versions == versions || (!history[eye].empty() && pass_ts[eye] == history[eye].back()->ts);
    }
};

StereoNextCoordinator::StereoNextCoordinator(NextSession session) : StereoNextCoordinator(std::move(session), Options{}) {}

StereoNextCoordinator::StereoNextCoordinator(NextSession session, Options options) : state_(std::make_unique<State>()) {
    const NextModelInfo& info = session.info();
    if (info.input_channels != 6 * info.temporal_frames || (info.output_size != 8 && info.output_size != 12)) {
        throw std::runtime_error("NEXT shared model requires 6*T input channels and 8 or 12 outputs");
    }
    state_->keep = static_cast<size_t>(std::max(2, (info.temporal_frames - 1) * info.frame_stride + 2));
    core_ = std::make_shared<Core>(std::move(session), std::move(options));
}

StereoNextCoordinator::StereoNextCoordinator(ShareModel, const StereoNextCoordinator& base)
    : core_(base.core_), state_(std::make_unique<State>()) {}

StereoNextCoordinator::~StereoNextCoordinator() = default;

void StereoNextCoordinator::submit(EyeId eye, cv::Mat bgr, std::optional<double> capture_ts) {
    auto frame = std::make_shared<Frame>();
    frame->ts = capture_ts ? *capture_ts : core_->options.clock();
    // Here and not in the pass, where the other eye would wait for it
    frame->small = core_->input[0].resize(bgr);
    frame->bgr = std::move(bgr);
    State& s = *state_;
    {
        std::lock_guard lock(s.mutex);
        auto& history = s.history[side(eye)];
        if (!history.empty() && frame->ts - history.back()->ts > kStaleAfterS) history.clear();
        history.push_back(std::move(frame));
        if (history.size() > s.keep) history.pop_front();
        ++s.versions[side(eye)];
    }
    s.submitted.notify_all();
}

void StereoNextCoordinator::reset_eye(EyeId eye) {
    std::lock_guard lock(state_->mutex);
    state_->history[side(eye)].clear();
}

bool StereoNextCoordinator::peer_active(EyeId eye) const {
    std::optional<double> last;
    {
        std::lock_guard lock(state_->mutex);
        const auto& history = state_->history[1 - side(eye)];
        if (!history.empty()) last = history.back()->ts;
    }
    return last && core_->options.clock() - *last <= kPeerActiveS;
}

bool StereoNextCoordinator::supports_single_eye() const { return info().hybrid && info().output_size == 12; }

void StereoNextCoordinator::set_paired(bool paired) {
    std::lock_guard lock(state_->mutex);
    state_->paired = paired;
}

NextEyeOutput StereoNextCoordinator::run(EyeId eye, double base_cutoff, double base_beta) {
    Core& core = *core_;
    State& s = *state_;
    const size_t own = side(eye);
    if (core.session.in_parts()) {
        FramePtr newest;
        {
            std::lock_guard lock(s.mutex);
            if (!s.covers(own) && !s.history[own].empty()) newest = s.history[own].back();
        }
        if (newest) core.features(own, newest.get());
    }
    {
        std::unique_lock lock(s.mutex);
        if (const auto& frames = s.history[own]; s.paired && !frames.empty()) {
            const double ts = frames.back()->ts;
            s.submitted.wait_for(lock, std::chrono::duration<double>(core.options.pair_wait_s), [&] {
                const auto& other = s.history[1 - own];
                return other.empty() || other.back()->ts >= ts || ts - other.back()->ts > kStaleAfterS;
            });
        }
    }

    std::lock_guard infer_lock(core.infer_mutex);
    State::Versions versions;
    {
        std::lock_guard lock(s.mutex);
        if (s.covers(own)) {
            s.served[own] = s.pass;
            return eye_output(s.pass->result, eye);
        }
    }
    // Two passes right after each other, one per eye, would show the smoother a lid that moves within 3 ms instead of a frame's
    // time. It takes that for a blink and holds the gaze
    if (const double wait = core.last_pass_s + core.options.pass_gap_s - now_s(); wait > 0) sleep_s(wait);
    {
        std::lock_guard lock(s.mutex);
        versions = s.versions;
        for (size_t i = 0; i < 2; ++i) s.snapshot[i].assign(s.history[i].begin(), s.history[i].end());
    }

    RawPass raw = infer(core.options.clock());
    const double now = core.options.clock();
    core.refinement->process(raw.outputs, kSharedGazeYSign, raw.valid, now);
    auto pass = std::make_shared<SharedPass>(core.filter.process(raw.outputs, raw.valid, base_cutoff, base_beta, now));

    core.last_pass_s = now_s();

    std::lock_guard lock(s.mutex);
    pass->pass_id = s.pass ? s.pass->pass_id + 1 : 0;
    s.pass = pass;
    s.pass_versions = versions;
    const EyePair valid{raw.valid.left, raw.valid.right};
    for (size_t i = 0; i < 2; ++i) {
        s.pass_ts[i] = valid[i] && !s.snapshot[i].empty() ? std::optional(s.snapshot[i].back()->ts) : std::nullopt;
    }
    s.mode = std::move(raw.mode);
    s.served[own] = pass;
    return eye_output(pass->result, eye);
}

StereoNextCoordinator::RawPass StereoNextCoordinator::infer(double now) {
    const auto& [left, right] = state_->snapshot;
    const bool fresh_left = !left.empty() && now - left.back()->ts <= kStaleAfterS;
    const bool fresh_right = !right.empty() && now - right.back()->ts <= kStaleAfterS;
    RawPass pass;
    pass.valid = {fresh_left, fresh_right};
    if (!fresh_left || !fresh_right) {
        pass.mode = fresh_left ? "left-only" : fresh_right ? "right-only" : "none";
    } else if (std::abs(left.back()->ts - right.back()->ts) <= kSyncWindowS) {
        pass.mode = "both-synced";
    } else if (std::max(motion(left), motion(right)) <= kStableMotion) {
        pass.mode = "both-stable";
    } else {
        const bool newest_is_left = left.back()->ts > right.back()->ts;
        pass.valid = {newest_is_left, !newest_is_left};
        pass.mode = newest_is_left ? "left-fresh" : "right-fresh";
    }

    const EyePair valid{pass.valid.left, pass.valid.right};
    if (core_->session.in_parts()) {
        std::array<NextFeaturesPtr, 2> features;
        for (size_t eye = 0; eye < 2; ++eye) {
            features[eye] = core_->features(eye, valid[eye] ? state_->snapshot[eye].back().get() : nullptr);
        }
        pass.outputs = core_->session.join(*features[0], *features[1]);
        return pass;
    }

    const auto frames = static_cast<size_t>(info().temporal_frames), stride = static_cast<size_t>(info().frame_stride);
    for (size_t eye = 0; eye < 2; ++eye) {
        const auto& history = state_->snapshot[eye];
        for (size_t k = 0; k < frames; ++k) {
            const size_t age = (frames - 1 - k) * stride;
            core_->input[0].set(2 * k + eye, valid[eye] ? history[age < history.size() ? history.size() - 1 - age : 0]->small : cv::Mat());
        }
    }
    pass.outputs = core_->session.run(core_->input[0].tensor());
    return pass;
}

void StereoNextCoordinator::mark_changed() {
    std::lock_guard lock(state_->mutex);
    ++state_->versions[0];
}

SharedPassPtr StereoNextCoordinator::served_pass(EyeId eye) const {
    std::lock_guard lock(state_->mutex);
    return state_->served[side(eye)];
}

std::optional<cv::Point2d> StereoNextCoordinator::raw_gaze() const {
    std::lock_guard lock(state_->mutex);
    return state_->pass ? state_->pass->raw_gaze : std::nullopt;
}

std::optional<cv::Point2d> StereoNextCoordinator::dfr_gaze() const {
    std::lock_guard lock(state_->mutex);
    return state_->pass ? state_->pass->dfr_gaze : std::nullopt;
}

std::string StereoNextCoordinator::last_mode() const {
    std::lock_guard lock(state_->mutex);
    return state_->mode;
}

const NextModelInfo& StereoNextCoordinator::info() const { return core_->session.info(); }
std::shared_ptr<NextRefinement> StereoNextCoordinator::refinement() const { return core_->refinement; }
std::shared_ptr<NextExpressionCoupler> StereoNextCoordinator::expression_coupler() const { return core_->coupler; }

// ---- The app's coordinator ----

namespace {

using CoordinatorKey = std::tuple<std::string, std::string, bool>;  // headset, size, GPU

struct Shared {
    std::mutex load_mutex;  // held while a model loads; taken before mutex
    std::optional<CoordinatorKey> key;
    std::mutex mutex;
    std::shared_ptr<StereoNextCoordinator> current;
    std::atomic<int64_t> generation{0};

    void put(std::shared_ptr<StereoNextCoordinator> next) {
        std::lock_guard lock(mutex);
        current.swap(next);  // the old one is freed after the lock
    }
};

// Never destroyed: a model must not outlive ONNX Runtime
Shared& shared() {
    static Shared* instance = new Shared;
    return *instance;
}

std::shared_ptr<StereoNextCoordinator> load_coordinator(std::string_view variant, bool use_gpu) {
    try {
        const std::optional<std::string> path = stereo_model_file(variant);
        if (!path) {
            logger.info("No shared NEXT model for variant {}; using the per-eye model for both eyes.", split_variant(variant).hmd);
            return nullptr;
        }
        auto coordinator = std::make_shared<StereoNextCoordinator>(
            load_next_session(*path, use_gpu, "NEXT Stereo", os::is_steam_frame() ? 2 : 1));
        logger.info("NEXT shared model loaded: {}", *path);
        return coordinator;
    } catch (const std::exception& e) {
        logger.warning("NEXT Stereo session unavailable ({}); falling back to the per-eye model.", e.what());
        return nullptr;
    }
}

}  // namespace

std::optional<std::string> stereo_model_file(std::string_view variant, const ModelExists& exists) {
    std::string path = model_file_for_variant(variant, exists);
    std::error_code error;
    if (!(exists ? exists(path) : std::filesystem::exists(paths::resource(path), error))) return std::nullopt;
    return path;
}

std::shared_ptr<StereoNextCoordinator> get_stereo_coordinator(std::string_view variant, bool use_gpu) {
    Shared& s = shared();
    ModelVariant choice = split_variant(variant);
    CoordinatorKey key{std::move(choice.hmd), std::move(choice.size), use_gpu};
    std::lock_guard loading(s.load_mutex);
    if (s.key == key) return current_coordinator();
    s.put(nullptr);
    std::shared_ptr<StereoNextCoordinator> coordinator = load_coordinator(variant, use_gpu);
    s.key = std::move(key);
    s.put(coordinator);
    ++s.generation;
    return coordinator;
}

int64_t coordinator_generation() { return shared().generation; }

std::shared_ptr<StereoNextCoordinator> current_coordinator() {
    Shared& s = shared();
    std::lock_guard lock(s.mutex);
    return s.current;
}

void release_stereo_coordinator() {
    Shared& s = shared();
    std::lock_guard loading(s.load_mutex);
    s.key.reset();
    s.put(nullptr);
    ++s.generation;
}

}  // namespace etvr
