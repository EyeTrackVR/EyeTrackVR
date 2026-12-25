// The shared NEXT model: one inference for both eyes, fed and read by both eye threads (next_stereo_model.py)
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <opencv2/core.hpp>

#include "core/clock.hpp"
#include "core/eye.hpp"
#include "next/next_eye_coupling.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_model.hpp"
#include "next/next_refinement.hpp"
#include "next/next_session.hpp"
#include "next/next_smooth.hpp"

namespace etvr {

// Everything one inference gave, filtered. Gaze in the model's space with y up, before any calibration
struct SharedPass {
    int64_t pass_id = -1;  // counts up from 0
    // Brow, lid, squeeze of the left eye, the same of the right eye, fused gaze x, y
    std::array<float, 8> result{};
    bool both_eyes = false;  // both eyes had a usable picture
    double ts = 0.0;         // now_s() when it was done
    // Only from models with a gaze per eye
    std::optional<EyeGaze> eye_gaze;      // smoothed, for VRChat
    std::optional<EyeGaze> raw_eye_gaze;  // no smoothing
    std::optional<EyeGaze> dfr_eye_gaze;  // lightly filtered, for foveated rendering
    // Left, right; an eye is nullopt until it had a usable reading. nullopt for a model without a pupil output
    std::optional<std::array<std::optional<double>, 2>> pupil;
    // The fused gaze
    std::optional<cv::Point2d> raw_gaze;
    std::optional<cv::Point2d> dfr_gaze;

    std::optional<double> pupil_of(EyeId eye) const { return pupil ? (*pupil)[eye == EyeId::Left ? 0 : 1] : std::nullopt; }
};
using SharedPassPtr = std::shared_ptr<const SharedPass>;

// The filters behind the shared model. Not thread-safe: the coordinator calls it for one pass at a time
class StereoNextFilter {
public:
    // now: now_s(), the filters start there
    StereoNextFilter(bool tangents, double now, double gaze_y_sign = kSharedGazeYSign);
    ~StereoNextFilter();
    StereoNextFilter(const StereoNextFilter&) = delete;
    StereoNextFilter& operator=(const StereoNextFilter&) = delete;

    // outputs: 8 or 12 values, already refined. An eye that is not valid keeps its last lids, brow and pupil.
    // base_cutoff and base_beta are the One Euro settings. Leaves pass_id at -1 and sets ts to now
    SharedPass process(const NextOutputs& outputs, EyesValid valid, double base_cutoff, double base_beta, double now);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Pairs the two eyes' frames, runs the model once per pair and hands each eye its half.
// Threads: each eye thread submits its frame and then calls run(); every method is safe from any thread. The object is
// shared (std::shared_ptr) by both eye threads and the calibration runs, and lives as long as one of them holds it
class StereoNextCoordinator {
public:
    struct Options {
        std::function<double()> clock = now_s;
        // Real time, whatever the clock
        double pair_wait_s = 0.008;
        double pass_gap_s = 0.008;  // from the end of one pass to the start of the next
    };

    // Throws when the model is not a model of both eyes
    explicit StereoNextCoordinator(NextSession session);
    StereoNextCoordinator(NextSession session, Options options);
    virtual ~StereoNextCoordinator();
    StereoNextCoordinator(const StereoNextCoordinator&) = delete;
    StereoNextCoordinator& operator=(const StereoNextCoordinator&) = delete;

    // bgr: CV_8UC3 of any size. Kept without a copy, so its pixels must not change afterwards.
    // capture_ts: now_s() at capture; nullopt for now
    virtual void submit(EyeId eye, cv::Mat bgr, std::optional<double> capture_ts);
    // Drops this eye's earlier frames, for a picture that was turned or cropped anew
    void reset_eye(EyeId eye);
    // The other eye submitted within the last second
    virtual bool peer_active(EyeId eye) const;
    // True (every hybrid model): run() also works with one eye alone. Else only while peer_active()
    virtual bool supports_single_eye() const;
    // Set when both cameras deliver together (Bigscreen, Steam Frame): run() then waits shortly for the other eye's frame
    virtual void set_paired(bool paired);

    // This eye's outputs for its newest frame. Blocks for the other eye's frame (set_paired) and for the inference, or
    // returns at once with the result of a pass that already had this frame. The two settings as in StereoNextFilter.
    // Throws when the inference fails
    virtual NextEyeOutput run(EyeId eye, double base_cutoff, double base_beta);

    // The pass this eye's last run() was served from; nullptr before the first
    SharedPassPtr served_pass(EyeId eye) const;
    // Fused gaze of the newest pass of either eye; nullopt before the first
    std::optional<cv::Point2d> raw_gaze() const;
    std::optional<cv::Point2d> dfr_gaze() const;
    // Which eyes the newest pass used and why: "none", "both-synced", "both-stable", "left-only", "right-only",
    // "left-fresh", "right-fresh" or "quest"
    std::string last_mode() const;

    const NextModelInfo& info() const;                                   // path and gaze_space of the model
    std::shared_ptr<NextRefinement> refinement() const;                  // never nullptr
    std::shared_ptr<NextExpressionCoupler> expression_coupler() const;  // never nullptr

protected:
    struct RawPass {
        NextOutputs outputs;
        EyesValid valid;
        std::string mode;  // see last_mode()
    };

    // Uses the model, filters, refinement, coupler and clock of base, with frames and results of its own. Passes of the
    // two never run at the same time
    struct ShareModel {};
    StereoNextCoordinator(ShareModel, const StereoNextCoordinator& base);
    // The raw outputs for the frames run() found. Called by run() in the inference lock
    virtual RawPass infer(double now);
    // Makes the next run() a new pass although no frame came
    void mark_changed();

private:
    friend std::shared_ptr<StereoNextCoordinator> remote_coordinator(const std::shared_ptr<StereoNextCoordinator>& base);

    struct Core;   // what ShareModel shares
    struct State;  // frames and results
    std::shared_ptr<Core> core_;
    std::unique_ptr<State> state_;
    std::shared_ptr<StereoNextCoordinator> quest_remote_;  // only for remote_coordinator
};

// The model file for a variant ("BSB LARGE"), relative to the resource folder; nullopt when it is not there
std::optional<std::string> stereo_model_file(std::string_view variant, const ModelExists& exists = {});

// The one coordinator of the app for this choice, made on first use: the other eye thread then blocks here until the
// model has loaded. nullptr when the model is missing or does not load: each eye then uses its own NextRunner. Never
// throws; a failure is logged and not tried again until the choice changes
std::shared_ptr<StereoNextCoordinator> get_stereo_coordinator(std::string_view variant, bool use_gpu = false);
// Counts every change of what get_stereo_coordinator returns, so callers can keep its answer. Never blocks
int64_t coordinator_generation();
// The coordinator in use, or nullptr, also while one is still loading. Never blocks
std::shared_ptr<StereoNextCoordinator> current_coordinator();
// Frees the model while ONNX Runtime is still there, once no eye thread runs. For tests: the app ends with std::_Exit instead
void release_stereo_coordinator();

}  // namespace etvr
