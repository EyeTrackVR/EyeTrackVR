#include "trackers/eye_falloff.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace etvr {
namespace {

constexpr double kNoiseAlpha = 0.03;
constexpr int kMinSamples = 8;  // of a grid cell, before it is trusted
constexpr double kNoiseRatio = 1.8;
constexpr double kNoiseFloor = 0.05;
// Independent again only once the distance drops to this fraction of the threshold
constexpr double kRecover = 0.7;
constexpr double kClosed = 0.25;  // openness
constexpr double kStaleS = 0.5;
constexpr size_t kAverageWindow = 15;
// A longer pause says nothing about speed
constexpr double kMaxPauseS = 1.0;

EyeId other_eye(EyeId eye) { return eye == EyeId::Left ? EyeId::Right : EyeId::Left; }

int grid_index(double value, int size) {
    // NaN lands in the first cell
    const double index = (value + 1.0) * (size / 2.0);
    return index > 0 ? static_cast<int>(std::min(index, size - 1.0)) : 0;
}

double push_average(std::deque<double>& values, double value) {
    values.push_back(value);
    if (values.size() > kAverageWindow) values.pop_front();
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

double distance(cv::Point2d a, cv::Point2d b) {
    const cv::Point2d d = a - b;
    return std::sqrt(d.x * d.x + d.y * d.y);
}

}  // namespace

EyeFalloff& EyeFalloff::shared() {
    static EyeFalloff falloff;
    return falloff;
}

void EyeFalloff::set_openness(EyeId eye, double openness) {
    std::lock_guard lock(mutex_);
    state(eye).openness = openness;
}

double EyeFalloff::update_velocity(EyeId eye, cv::Point2d gaze, double now) {
    std::lock_guard lock(mutex_);
    Eye& e = state(eye);
    const std::optional<cv::Point2d> previous = std::exchange(e.past_gaze, gaze);
    const double elapsed = now - std::exchange(e.past_gaze_t, now);
    if (!previous || elapsed <= 0 || elapsed > kMaxPauseS) return 0.0;
    const double speed = distance(gaze, *previous) / elapsed;
    e.velocity = push_average(e.speeds, speed);
    return speed;
}

void EyeFalloff::update_keypoint_noise(EyeId eye, cv::Point2d pupil, double roi_diagonal) {
    std::lock_guard lock(mutex_);
    Eye& e = state(eye);
    const std::optional<cv::Point2d> previous = std::exchange(e.past_pupil, pupil);
    if (!previous || roi_diagonal < 1.0) return;
    e.keypoint_noise = push_average(e.jitters, distance(pupil, *previous) / roi_diagonal);
}

EyeId EyeFalloff::pick_stable_eye(cv::Point2d gaze) const {
    const int x = grid_index(gaze.x, kGrid);
    const int y = grid_index(gaze.y, kGrid);
    const Eye& left = state(EyeId::Left);
    const Eye& right = state(EyeId::Right);
    const Cell& l = left.grid[x][y];
    const Cell& r = right.grid[x][y];
    if (l.count >= kMinSamples && r.count >= kMinSamples) {
        if (l.noise > kNoiseFloor && l.noise > r.noise * kNoiseRatio) return EyeId::Right;
        if (r.noise > kNoiseFloor && r.noise > l.noise * kNoiseRatio) return EyeId::Left;
    }
    return left.velocity + left.keypoint_noise <= right.velocity + right.keypoint_noise ? EyeId::Left : EyeId::Right;
}

cv::Point2d EyeFalloff::apply(const Settings& settings, EyeId eye, cv::Point2d gaze, double speed, double now) {
    if (!settings.gui_right_eye_dominant && !settings.gui_left_eye_dominant && !settings.gui_outer_side_falloff) return gaze;

    std::lock_guard lock(mutex_);
    Eye& self = state(eye);
    const Eye& other = state(other_eye(eye));
    if (self.openness >= kClosed) self.gaze = gaze;
    self.reported_at = now;
    if (!other.reported_at || now - *other.reported_at > kStaleS) return gaze;

    // One eye closed: it follows the open one, and reads as unsteady
    if (self.openness < kClosed && other.openness >= kClosed) {
        self.velocity = std::max(self.velocity, other.velocity * 2.0 + 0.5);
        return other.gaze;
    }

    const cv::Point2d left = state(EyeId::Left).gaze;
    const cv::Point2d right = state(EyeId::Right).gaze;
    const double apart = distance(left, right);
    const double threshold = settings.gui_eye_dominant_diff_thresh;
    if (apart <= threshold && !latched_) return gaze;

    // The user's choice wins
    if (settings.gui_right_eye_dominant || settings.gui_left_eye_dominant) {
        latched_.reset();
        return settings.gui_right_eye_dominant ? right : left;
    }

    if (apart > threshold) {
        const cv::Point2d middle = (left + right) * 0.5;
        Cell& cell = self.grid[grid_index(middle.x, kGrid)][grid_index(middle.y, kGrid)];
        cell.noise += kNoiseAlpha * (speed - cell.noise);
        cell.count = std::min(cell.count + 1, kMinSamples * 4);
        // Chosen once per divergence, then kept
        if (!latched_) latched_ = pick_stable_eye(middle);
    } else if (apart < threshold * kRecover) {
        latched_.reset();
        return gaze;
    }
    return state(latched_.value_or(EyeId::Right)).gaze;  // no latch: a gaze that is not a number
}

double EyeFalloff::velocity(EyeId eye) const {
    std::lock_guard lock(mutex_);
    return state(eye).velocity;
}

double EyeFalloff::keypoint_noise(EyeId eye) const {
    std::lock_guard lock(mutex_);
    return state(eye).keypoint_noise;
}

std::optional<EyeId> EyeFalloff::latched_eye() const {
    std::lock_guard lock(mutex_);
    return latched_;
}

}  // namespace etvr
