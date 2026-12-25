#include "calibration/gaze_capture.hpp"

#include <algorithm>
#include <cmath>

#include "next/refinement_math.hpp"

namespace etvr {
namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();

constexpr double kOpenFraction = 0.5;
constexpr double kMinOpenLid = 0.05;
// The usual lid reading of a growing trace is taken again every this many frames
constexpr size_t kLidRefreshFrames = 30;
constexpr double kRestRatio = 3.0;
constexpr double kRestFloor = 0.01;
// Scatter is how far from their middle this share of the frames stays, not the single farthest one
constexpr double kScatterShare = 0.9;
// Fewer open-eye frames than this in a stretch say nothing about it
constexpr size_t kMinFrames = 3;
constexpr double kPollS = 0.01;

double scatter_of(const std::vector<TraceFrame>& frames, double min_lid) {
    std::vector<double> xs, ys;
    for (const TraceFrame& frame : frames) {
        const smartcal::Sample& sample = frame.sample;
        // A model can give NaN, which can't be sorted
        if (!(sample.lid >= min_lid) || !std::isfinite(sample.x) || !std::isfinite(sample.y)) continue;
        xs.push_back(sample.x);
        ys.push_back(sample.y);
    }
    if (xs.size() < kMinFrames) return kInfinity;
    const double mx = refinement::median(xs), my = refinement::median(ys);
    std::vector<double> distances(xs.size());
    for (size_t i = 0; i < xs.size(); ++i) distances[i] = std::hypot(xs[i] - mx, ys[i] - my);
    std::sort(distances.begin(), distances.end());
    const double at = static_cast<double>(distances.size() - 1) * kScatterShare;
    const auto below = static_cast<size_t>(at);
    const size_t above = std::min(below + 1, distances.size() - 1);
    return distances[below] + (distances[above] - distances[below]) * (at - static_cast<double>(below));
}

}  // namespace

double open_lid(std::vector<double> lids) {
    lids.erase(std::remove_if(lids.begin(), lids.end(), [](double lid) { return std::isnan(lid); }), lids.end());
    if (lids.empty()) return kOpenLid;
    return std::max(kMinOpenLid, std::min(kOpenLid, kOpenFraction * refinement::median(std::move(lids))));
}

GazeTrace::GazeTrace(std::span<CalibrationEye* const> eyes, std::function<double()> now, std::function<void(double)> sleep)
    : eyes_(eyes.begin(), eyes.end()), now_(std::move(now)), sleep_(std::move(sleep)) {
    for (CalibrationEye* eye : eyes_) eye->start_trace();
}

GazeTrace::~GazeTrace() { close(); }

std::vector<GazeTrace::EyeFrames> GazeTrace::frames(double start, double end) const {
    std::vector<EyeFrames> all;
    all.reserve(eyes_.size());
    for (CalibrationEye* eye : eyes_) all.push_back({eye, eye->trace(start, end)});
    return all;
}

double GazeTrace::open_lid(const CalibrationEye& eye) {
    LidLevel& known = open_lids_[&eye];
    const size_t size = eye.trace_size();
    if (size > 0 && (known.frames == 0 || size >= known.frames + kLidRefreshFrames)) {
        std::vector<double> lids;
        for (const TraceFrame& frame : eye.trace()) lids.push_back(frame.sample.lid);
        known = {lids.size(), etvr::open_lid(std::move(lids))};
    }
    return known.level;
}

double GazeTrace::scatter(double start, double end) {
    std::optional<double> worst;
    for (const auto& [eye, frames] : frames(start, end)) {
        const double scatter = scatter_of(frames, open_lid(*eye));
        if (std::isfinite(scatter)) worst = std::max(worst.value_or(scatter), scatter);
    }
    return worst.value_or(kInfinity);
}

bool GazeTrace::wait_until_resting(double timeout_s, double rest_s, const KeepGoing& keep_going) {
    const double started = now_();
    stretch_.reset();
    while (true) {
        const double now = now_();
        const std::optional<double> settled = now - started >= kSettleS ? std::optional(scatter(now - kSettleS, now)) : std::nullopt;
        if (settled) steadiest_ = std::min(steadiest_, *settled);
        if (now - started >= rest_s) {
            const double current = rest_s == kSettleS ? *settled : scatter(now - rest_s, now);
            if (std::isfinite(current) && (!stretch_ || current < stretch_->scatter)) stretch_ = {current, now - rest_s, now};
            const double limit = std::min(kRestCeiling, std::max(kRestFloor, kRestRatio * steadiest_));
            if (std::isfinite(steadiest_) && current <= limit) return true;
        }
        if (now - started >= timeout_s || (keep_going && !keep_going())) return false;
        sleep_(kPollS);
    }
}

std::optional<std::pair<double, double>> GazeTrace::steadiest_stretch() const {
    if (!stretch_ || stretch_->scatter > kUnrestedCeiling) return std::nullopt;
    return std::pair(stretch_->start, stretch_->end);
}

std::map<EyeId, std::vector<TraceFrame>> GazeTrace::close() {
    std::map<EyeId, std::vector<TraceFrame>> traces;
    if (std::exchange(closed_, true)) return traces;
    for (CalibrationEye* eye : eyes_) traces[eye->eye_id()] = eye->stop_trace();
    return traces;
}

}  // namespace etvr
