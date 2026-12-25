#include "next/next_smooth.hpp"

#include <algorithm>
#include <cmath>

namespace etvr {
namespace {

enum : size_t { kBrowL, kLidL, kSqueezeL, kBrowR, kLidR, kSqueezeR, kGaze, kGazeL = 8, kGazeR = 10 };

constexpr SnapBand kLidBand{0.035, 0.03, 0.10};
constexpr SnapBand kBrowBand{0.14, 0.04, 0.14};
constexpr SnapBand kSqueezeBand{0.07, 0.04, 0.14};

constexpr double kPersistS = 0.02;  // a move must have lasted this long
constexpr double kFollowS = 0.08;   // after a real move the value follows with kFastTauS for this long
constexpr double kFastTauS = 0.012;
constexpr double kMinDtS = 1e-4;
constexpr double kWinkS = 0.25;  // an eye shut for longer than this winks: the other one leads

// Of BlinkGate. Rates are lid openness per second
constexpr double kDropRate = 3.5;
constexpr double kClosed = 0.18;
constexpr double kBack = 0.7;
constexpr double kStillRate = 4.0;
constexpr double kReleaseS = 0.05;
constexpr double kSettleS = 0.2;

double length(cv::Vec2d v) { return std::sqrt(v.dot(v)); }
double fraction(double dt, double tau) { return 1.0 - std::exp(-dt / tau); }

cv::Vec2d pair_at(const std::array<double, 12>& values, size_t index) { return {values[index], values[index + 1]}; }

}  // namespace

cv::Vec2d Snap::operator()(double t, cv::Vec2d x, double dt, double trust) {
    if (!value_) {
        value_ = x;
        velocity_ = {0.0, 0.0};
        record(t, x);
        return x;
    }
    if (trust <= 0) {
        recorded_ = 0;
        velocity_ = {0.0, 0.0};
        return *value_;
    }
    const cv::Vec2d s = *value_;
    const cv::Vec2d error = x - s;
    double move = length(error);
    // The move counts only as far as the samples just before were already there
    bool seen = false;
    const double last = recorded_ > 0 ? history_[(recorded_ - 1) % history_.size()].first : 0.0;
    for (size_t i = 0; i < std::min(recorded_, history_.size()); ++i) {
        const auto& [at, sample] = history_[i];
        if (t - at <= kPersistS + 1e-9 || (at == last && t - at <= 0.1)) {
            const cv::Vec2d earlier = sample - s;
            seen = true;
            move = earlier.dot(error) > 0 ? std::min(move, length(earlier)) : 0.0;
        }
    }
    if (!seen) move = std::min(move, band_.d0);
    record(t, x);

    double u = std::min(std::max((move - band_.d0) / (band_.d1 - band_.d0), 0.0), 1.0);
    u = u * u * (3 - 2 * u);
    const double slow = fraction(dt, band_.tau);
    double a = slow + (1 - slow) * u;
    if (u >= 1) moved_at_ = t;
    if (t - moved_at_ < kFollowS) a = std::max(a, fraction(dt, kFastTauS));
    a *= trust;

    const cv::Vec2d ahead = velocity_ * (lead_ * dt * (1 - u));
    const cv::Vec2d next = s + ahead + (error - ahead) * a;
    velocity_ = (velocity_ + ((next - s) * (1.0 / std::max(dt, kMinDtS)) - velocity_) * fraction(dt, 0.15)) * (1 - u);
    value_ = next;
    return next;
}

double BlinkGate::operator()(double t, double lid, double dt) {
    if (!lid_) {
        lid_ = ref_ = lid;
        return 1.0;
    }
    const double rate = (lid - *lid_) / std::max(dt, kMinDtS);
    lid_ = lid;
    if (!held_) {
        if (!(rate < -kDropRate || lid < kClosed)) {
            ref_ += fraction(dt, 0.5) * (lid - ref_);
            return 1.0;
        }
        held_ = true;
        still_since_.reset();
    }
    if (std::abs(rate) > kStillRate || lid < kClosed) {
        still_since_.reset();
        return 0.0;
    }
    if (!still_since_) still_since_ = t;
    const bool back = lid >= std::max(kClosed + 0.15, kBack * ref_);
    if ((back && t - *still_since_ >= kReleaseS) || t - *still_since_ >= kSettleS) {
        held_ = false;
        ref_ = lid;
        return 1.0;
    }
    return 0.0;
}

Smoother::Smoother()
    : expressions_{Snap(kBrowBand), Snap(kLidBand), Snap(kSqueezeBand), Snap(kBrowBand), Snap(kLidBand), Snap(kSqueezeBand)} {}

void Smoother::set_gaze_band(SnapBand band) {
    for (Snap* snap : {&both_, &left_, &right_}) snap->set_band(band);
}

std::array<float, 12> Smoother::operator()(double t, const std::array<double, 12>& raw, bool valid_left, bool valid_right, bool gaze_only) {
    if (!t_) t_ = t - 1.0 / 60.0;
    const double dt = std::min(std::max(t - *t_, kMinDtS), 0.25);
    t_ = t;
    dt_ = dt;
    const std::array<bool, 2> valid{valid_left, valid_right};
    trust_ = {1.0, 1.0};
    for (size_t eye = 0; eye < 2; ++eye) {
        if (valid[eye]) trust_[eye] = gates_[eye](t, raw[3 * eye + kLidL], dt);
    }
    if (!gaze_only) {
        for (size_t eye = 0; eye < 2; ++eye) {
            if (!valid[eye]) continue;
            for (const size_t channel : {kBrowL, kLidL, kSqueezeL}) {
                const size_t i = 3 * eye + channel;
                out_[i] = expressions_[i](t, {raw[i], 0.0}, dt, channel == kBrowL ? trust_[eye] : 1.0)[0];
            }
        }
    }

    std::array<bool, 2> open{}, gone{};
    for (size_t eye = 0; eye < 2; ++eye) {
        open[eye] = valid[eye] && trust_[eye] > 0;
        if (open[eye] || !valid[eye]) {
            shut_since_[eye].reset();
        } else if (!shut_since_[eye]) {
            shut_since_[eye] = t;
        }
        gone[eye] = !valid[eye] || (shut_since_[eye] && t - *shut_since_[eye] > kWinkS);
    }
    const Source source = open[0] && open[1]   ? Source::Both
                          : open[0] && gone[1] ? Source::Left
                          : open[1] && gone[0] ? Source::Right
                                               : Source::None;
    const auto store = [&](size_t index, cv::Vec2d value) {
        out_[index] = value[0];
        out_[index + 1] = value[1];
    };
    const cv::Vec2d fused = pair_at(raw, kGaze);
    if (source == Source::None) {
        if (valid_left || valid_right) store(kGaze, both_(t, fused, dt, 0.0));
    } else {
        cv::Vec2d x = fused;
        if (source == Source::Both) {
            const double k = fraction(dt, 1.0);
            offsets_[0] += (fused - pair_at(raw, kGazeL) - offsets_[0]) * k;
            offsets_[1] += (fused - pair_at(raw, kGazeR) - offsets_[1]) * k;
            bump_ *= std::exp(-dt / 0.08);
        } else {
            const bool left = source == Source::Left;
            x = pair_at(raw, left ? kGazeL : kGazeR) + offsets_[left ? 0 : 1];
            if (t - source_since_ > 0.12) bump_ *= std::exp(-dt / 0.5);
        }
        if (source_ != Source::None && source != source_ && both_.value()) {
            bump_ = *both_.value() - x;
            source_since_ = t;
        }
        source_ = source;
        store(kGaze, both_(t, x + bump_, dt));
    }
    if (!gaze_only) {
        if (valid_left) store(kGazeL, left_(t, pair_at(raw, kGazeL), dt, trust_[0]));
        if (valid_right) store(kGazeR, right_(t, pair_at(raw, kGazeR), dt, trust_[1]));
    }

    std::array<float, 12> result;
    std::transform(out_.begin(), out_.end(), result.begin(), [](double v) { return static_cast<float>(v); });
    return result;
}

}  // namespace etvr
