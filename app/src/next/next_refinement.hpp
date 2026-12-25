// Per-user corrections on the raw outputs of the shared NEXT model: gaze (fitted by each Smart Calib run) and
// expressions (fitted by the guided expression run), and how both are fitted, stored and applied (next_refinement.py)
// Gaze here is in the model's space with y up, before any calibration; z is its atanh, where corrections are added
#pragma once
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_session.hpp"

namespace etvr::refinement {

inline constexpr double kMaxGazeDz = 0.6;   // the largest gaze correction, in z
inline constexpr double kGazeMinLid = 0.3;  // frames with a lid below this say nothing about gaze
inline constexpr double kLidNeutral = 0.75;
inline constexpr double kBrowNeutral = 0.5;
inline constexpr double kClosedMargin = 0.02;
inline constexpr double kPupilBrightTarget = 0.25;
inline constexpr double kPupilDimTarget = 0.75;

// low and high (rows) of x and y (columns)
using Range = cv::Matx22d;

// ---- The gaze refinement ----

// The gaze heads it can correct: both eyes together, the left eye alone, the right eye alone
enum class GazeSlot : int { Fused = 0, MonoL = 1, MonoR = 2 };
inline constexpr std::array<GazeSlot, 3> kGazeSlots = {GazeSlot::Fused, GazeSlot::MonoL, GazeSlot::MonoR};
std::string_view slot_name(GazeSlot slot);  // "fused", "mono_l", "mono_r"

// A linear correction from the model's features (L1). Matrices are CV_64F and not changed once built
struct ResidualAdapter {
    cv::Vec2d b;
    cv::Mat U;       // feat_dim x 2
    cv::Mat mu, sd;  // 1 x feat_dim
    std::optional<cv::Matx22d> A;
    double max_delta = kMaxGazeDz;
    std::optional<Range> x_range;  // z and the feature term are held inside these
    std::optional<Range> f_range;

    // The step to add to z. nullopt when the features have another size
    std::optional<cv::Vec2d> delta(cv::Vec2d z, std::span<const double> features) const;
};

// A small network on the model's spatial features (L3), on top of L1. Matrices are CV_32F and not changed once built
struct SpatialAdapter {
    cv::Mat mu, sd;  // 1 x channels
    cv::Mat W1;      // channels x width
    cv::Mat c;       // 1 x width
    cv::Mat W2;      // inputs x hidden
    cv::Mat b2;      // 1 x hidden
    cv::Mat W3;      // hidden x 2
    cv::Mat b3;      // 1 x 2
    int grid = 3;
    std::optional<Range> d_range;

    // tap: CV_32F, eyes x channels x height x width. nullopt when the shapes do not fit
    std::optional<cv::Vec2d> delta(const cv::Mat& tap, cv::Vec2d z) const;
};

struct GazeRefinement {
    std::string model;  // model_key() of the model it was fitted on
    std::optional<int> feat_dim;
    std::optional<std::array<int, 3>> tap_shape;
    std::array<std::optional<ResidualAdapter>, 3> slots;   // by GazeSlot
    std::array<std::optional<SpatialAdapter>, 3> spatial;  // by GazeSlot

    bool has_spatial() const { return spatial[0] || spatial[1] || spatial[2]; }
    // vec: 8 or 12 model outputs with y up. Returns it with its gaze corrected. feat and tap as in NextOutputs, may be
    // empty; without feat nothing changes. An eye that is not valid gets no correction, and the fused gaze then takes
    // the present eye's
    std::vector<double> apply(std::vector<double> vec, const cv::Mat& feat, EyesValid valid, const cv::Mat& tap = {}) const;

    // Settings::next_refine_gaze: base64 of a checksummed binary form. from_payload throws std::runtime_error
    std::string to_payload() const;
    static GazeRefinement from_payload(std::string_view text);
};

// Names a model file (no folder) in the payload: 16 hex digits
std::string model_key(std::string_view model);

// ---- The expression refinement ----

// The user's open eyelid as a function of gaze, and where it is closed
struct LidSurface {
    std::array<double, 6> o{};
    double closed = 0.0;
    std::optional<std::array<double, 4>> box;  // the gaze it was fitted on: x low, x high, y low, y high

    double open_at(cv::Point2d gaze) const;  // the lid reading of a relaxed open eye; NaN gaze counts as 0
    double apply(double lid, cv::Point2d gaze) const;  // 0 closed, kLidNeutral relaxed, 1 wide
};

struct Expression {
    double brow = 0.0;
    double lid = 0.0;
    double squeeze = 0.0;
};

struct EyeExpressionRefinement {
    std::optional<LidSurface> surface;
    std::optional<double> brow_neutral;
    std::optional<std::array<double, 2>> pupil_range;  // the readings in bright and in dim light

    Expression apply(Expression raw, cv::Point2d gaze) const;
    // lid is the raw lid. pupil itself when there is nothing to correct
    double apply_pupil(double pupil, bool present, double lid) const;
};

struct ExpressionRefinement {
    std::optional<std::string> model;  // the model's file name
    std::optional<int> feat_dim;
    std::optional<EyeExpressionRefinement> left;
    std::optional<EyeExpressionRefinement> right;

    // Settings::next_refine_expression. from_json throws on another format or on bad values
    Json to_json() const;
    static ExpressionRefinement from_json(const Json& json);
};

// ---- Recorded passes ----

// One model pass before any refinement
struct PassRecord {
    double t = 0.0;  // now_s()
    std::vector<double> vec;  // NextOutputs::values with y up
    cv::Mat feat;             // as in NextOutputs, may be empty
    EyesValid valid;
    std::optional<std::array<double, 2>> pupil;
    cv::Mat tap;  // NextOutputs::tap as CV_16F, may be empty

    double lid(EyeId eye) const { return vec[eye == EyeId::Left ? 1 : 4]; }
};
std::vector<PassRecord> frames_between(std::span<const PassRecord> frames, double start, double end);  // ends included

// What happened in an overlay run, in order. Also written to the run's recording as [t, kind, key]
struct CaptureEvent {
    double t = 0.0;    // now_s()
    std::string kind;  // "ready", "show", "held", "unrested", "capture", "captured", "end"
    Json key;          // the dot's index; for "ready" whether the gaze rested; null for "end"
};
// The (start, end) spans between "capture" and "captured", by dot
std::map<int, std::vector<std::pair<double, double>>> capture_windows(std::span<const CaptureEvent> events);

// ---- Fitting. Worker threads only: the gaze fit takes up to seconds ----

struct FitReport {
    std::string kind = "none";  // "none", "l1" or "l3": what was kept
    // Held-out errors in z. infinity when there was nothing to fit
    double loto_none = 0.0;
    std::optional<double> loto_l1;
    std::optional<double> alpha;
    int frames = 0;
    int targets = 0;
    std::optional<double> cv_base;
    std::optional<double> cv_l3;
};

struct SlotFit {
    std::optional<ResidualAdapter> l1;
    std::optional<SpatialAdapter> l3;
    FitReport report;
};
// One row per frame. z, z_target: CV_64F, n x 2. features: CV_64F, n x d. groups: n dot numbers.
// taps: CV_32F, n x eyes x channels x height x width, or empty for L1 only. Deterministic: it draws the numbers of
// numpy's default_rng(0)
SlotFit fit_gaze_slot(const cv::Mat& z, const cv::Mat& z_target, std::span<const int> groups, const cv::Mat& features,
                      const cv::Mat& taps = {});

struct GazeFit {
    std::optional<GazeRefinement> refinement;  // as it reads back from its payload
    std::map<GazeSlot, FitReport> reports;
};
// dot_frames: the passes captured on each dot. dot_targets: the raw gaze that looks at the dot; dots without one are
// skipped. model is the file name, tap_shape nullopt fits no L3
GazeFit fit_gaze_refinement(const std::map<int, std::vector<PassRecord>>& dot_frames, const std::map<int, cv::Point2d>& dot_targets,
                            std::span<const GazeSlot> slots, std::string_view model, std::optional<int> feat_dim,
                            std::optional<std::array<int, 3>> tap_shape);

// The raw gaze that to_tangents maps onto target, searched from start. nullopt when there is none in reach
std::optional<cv::Point2d> invert_mapping(const std::function<cv::Point2d(cv::Point2d)>& to_tangents, cv::Point2d target,
                                          cv::Point2d start, int iterations = 30, double tolerance = 1e-5);

// LidSurface::o from lid readings and the gaze they were read at
std::array<double, 6> fit_open_lid(std::span<const double> lids, std::span<const cv::Point2d> gaze, double ridge = 0.05);
// LidSurface::closed from the median closed and open readings. nullopt when that eye was not closed
std::optional<double> closed_end(std::optional<double> closed_reading, double open_reading);

using StepFrames = std::map<std::string, std::vector<PassRecord>>;  // by CaptureStep::name
// nullopt when neither eye has enough usable frames
std::optional<ExpressionRefinement> fit_expression_refinement(const StepFrames& steps, const std::optional<std::string>& model,
                                                              std::optional<int> feat_dim);

// ---- The guided expression run: which prompt, dot and capture comes when ----

inline constexpr const char* kStepNeutral = "neutral";
inline constexpr const char* kStepClosed = "closed";
inline constexpr const char* kStepPupilBright = "pupil_bright";
inline constexpr const char* kStepPupilDim = "pupil_dim";

struct CaptureStep {
    std::string name;
    std::string text_key;  // a lang key
    cv::Point2d dot{0.0, 0.0};
    double settle_s = 1.5;
    double capture_s = 1.5;
};
std::vector<CaptureStep> expression_steps(bool pupil = false);

struct CaptureAction {
    enum class Kind { Text, Dot, Capture, Captured, Done };
    Kind kind = Kind::Done;
    std::string value;  // Text: the lang key. Capture, Captured: the step's name
    cv::Point2d dot;    // Dot only
};

// Pure state machine, one thread. Call tick with now_s() until done
class ExpressionCaptureController {
public:
    explicit ExpressionCaptureController(std::vector<CaptureStep> steps);

    // What to do now, in order. After Text and Dot the settle time only starts with the next tick
    std::vector<CaptureAction> tick(double now);
    bool done() const { return phase_ == Phase::Done; }
    const CaptureStep* step() const { return done() ? nullptr : &steps_[index_]; }
    // The recorded passes that fall into the captures made so far
    StepFrames step_frames(std::span<const PassRecord> frames) const;

private:
    enum class Phase { Prompt, Settle, Capture, Done };
    std::vector<CaptureStep> steps_;
    size_t index_ = 0;
    Phase phase_ = Phase::Prompt;
    std::optional<double> phase_started_;
    std::map<std::string, std::vector<std::pair<double, double>>> windows_;
};

}  // namespace etvr::refinement

namespace etvr {

// The refinements in effect for one shared NEXT model, and the recorder of its passes. Safe from any thread; nothing
// here blocks for longer than a copy. Runs that use it hold the shared_ptr from StereoNextCoordinator::refinement()
class NextRefinement {
public:
    using GazeState = std::shared_ptr<const refinement::GazeRefinement>;
    using ExpressionState = std::shared_ptr<const refinement::ExpressionRefinement>;

    // model: the file name without its folder
    NextRefinement(std::string model, std::optional<int> feat_dim, std::optional<std::array<int, 3>> tap_shape = std::nullopt);

    const std::string& model() const { return model_; }
    std::optional<int> feat_dim() const { return feat_dim_; }
    std::optional<std::array<int, 3>> tap_shape() const { return tap_shape_; }

    // Eye threads, every frame: takes over next_refine_gaze and next_refine_expression when they changed.
    // Unreadable ones are logged and count as none
    void sync(const Settings& settings);

    // The loaded state, also when it is off because it was made on another model. nullptr for none
    GazeState gaze() const;
    ExpressionState expression() const;
    void set_gaze(GazeState state);
    void set_expression(ExpressionState state);
    // Whether the state was made on this model. Logs the first time one was not
    bool matches(const refinement::GazeRefinement& state) const;
    bool matches(const refinement::ExpressionRefinement& state) const;
    // Whether this eye's lids are being refined, so that the Smart Calib neutrals must stay off
    bool expression_active(EyeId eye) const;

    // A run turns off the refinement it is about to replace, and must turn it on again on every way out
    void suspend_gaze(bool suspended) { gaze_suspended_ = suspended; }
    void suspend_expression(bool suspended) { expression_suspended_ = suspended; }

    // Between these, process() keeps every pass. start drops what an earlier start kept
    void start_recording();
    std::vector<refinement::PassRecord> stop_recording();  // empty when not recording

    // Inference thread: records the pass, then corrects outputs.values and outputs.pupil in place.
    // gaze_y_sign turns the model's y into y up. now is the pass's time in the recording
    void process(NextOutputs& outputs, double gaze_y_sign, EyesValid valid, double now);

private:
    template <class State>
    struct Entry {
        std::shared_ptr<const State> state;
        bool ok = false;  // matches this model
    };
    void warn_mismatch(const char* what, const std::string& model, std::optional<int> feat_dim) const;

    const std::string model_;
    const std::string model_key_;
    const std::optional<int> feat_dim_;
    const std::optional<std::array<int, 3>> tap_shape_;

    std::mutex sync_mutex_;  // the three below; taken before mutex_
    bool synced_ = false;
    std::optional<std::string> gaze_source_;
    std::optional<Json> expression_source_;

    mutable std::mutex mutex_;  // the rest but the flags
    Entry<refinement::GazeRefinement> gaze_;
    Entry<refinement::ExpressionRefinement> expression_;
    std::optional<std::vector<refinement::PassRecord>> recording_;
    mutable std::set<std::string> warned_;

    std::atomic<bool> gaze_suspended_{false};
    std::atomic<bool> expression_suspended_{false};
};

}  // namespace etvr
