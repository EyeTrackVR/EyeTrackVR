#include "next/next_eye_coupling.hpp"

#include <algorithm>
#include <cmath>

#include "next/next_stereo_model.hpp"

namespace etvr {
namespace {

constexpr double kLidMaxSyncBelow = 0.24;
constexpr double kBrowMaxSyncBelow = 0.20;
constexpr double kSeparateRatio = 2.5;
constexpr double kEngageTauS = 0.25;
constexpr double kMissingTauS = 0.1;
constexpr size_t kCachePasses = 4;

SyncRange sync_range(double sync, double max_sync_below) {
    const double strength = std::min(1.0, std::max(0.0, sync / kSyncMax));
    const double sync_below = strength * max_sync_below;
    return {sync_below, sync_below * kSeparateRatio};
}

double smoothstep(double edge0, double edge1, double x) {
    if (edge1 <= edge0) return x < edge0 ? 0.0 : 1.0;
    const double t = std::min(1.0, std::max(0.0, (x - edge0) / (edge1 - edge0)));
    return t * t * (3.0 - 2.0 * t);
}

size_t side(EyeId eye) { return eye == EyeId::Left ? 0 : 1; }

}  // namespace

SyncRange lid_sync_range(double sync) { return sync_range(sync, kLidMaxSyncBelow); }
SyncRange brow_sync_range(double sync) { return sync_range(sync, kBrowMaxSyncBelow); }

double coupling_weight(double gap, SyncRange range) {
    if (range.separate_above <= 0.0) return 0.0;
    return 1.0 - smoothstep(range.sync_below, range.separate_above, std::abs(gap));
}

std::array<double, 2> NextExpressionCoupler::Channel::step(double left, double right, bool both, SyncRange range, double dt) {
    if (both) {
        // Lets go at once, so a wink is not late, and takes hold slowly
        const double target = coupling_weight(right - left, range);
        weight = target < weight ? target : weight + (target - weight) * (1.0 - std::exp(-dt / kEngageTauS));
        half_gap = 0.5 * (right - left);
    } else {
        weight *= std::exp(-dt / kMissingTauS);
    }
    return apply(left, right);
}

std::array<double, 2> NextExpressionCoupler::Channel::apply(double left, double right) const {
    const double shift = weight * half_gap;
    return {left + shift, right - shift};
}

void NextExpressionCoupler::publish(EyeId eye, std::shared_ptr<const ExpressionTransform> transform) {
    std::lock_guard lock(mutex_);
    transforms_[side(eye)].swap(transform);  // the old one is freed after the lock
}

std::optional<CoupledExpression> NextExpressionCoupler::couple(EyeId eye, const SharedPass& pass, SyncRange lid, SyncRange brow) {
    std::lock_guard lock(mutex_);
    if (const auto cached = cache_.find(pass.pass_id); cached != cache_.end()) return cached->second[side(eye)];
    const std::optional<Pair> pair = compute(pass, lid, brow);
    return pair ? std::optional((*pair)[side(eye)]) : std::nullopt;
}

std::optional<double> NextExpressionCoupler::peer_openness(EyeId eye, const SharedPass& pass) const {
    const size_t peer = 1 - side(eye);
    std::shared_ptr<const ExpressionTransform> transform;
    {
        std::lock_guard lock(mutex_);
        transform = transforms_[peer];
    }
    if (!transform) return std::nullopt;
    return transform->openness(pass.result[3 * peer + 1], pass.result[3 * peer + 2]).tuned;
}

std::optional<NextExpressionCoupler::Pair> NextExpressionCoupler::compute(const SharedPass& pass, SyncRange lid_range,
                                                                          SyncRange brow_range) {
    const auto& [left, right] = transforms_;
    if (!left || !right) return std::nullopt;
    const auto& r = pass.result;
    std::array<double, 2> lid{left->openness(r[1], r[2]).tuned, right->openness(r[4], r[5]).tuned};
    std::array<double, 2> brow{left->brow(r[0]), right->brow(r[3])};
    if (last_pass_ && pass.pass_id < *last_pass_) {
        lid = lid_.apply(lid[0], lid[1]);
        brow = brow_.apply(brow[0], brow[1]);
    } else {
        const double dt = last_ts_ ? std::min(1.0, std::max(0.0, pass.ts - *last_ts_)) : 0.0;
        last_pass_ = pass.pass_id;
        last_ts_ = pass.ts;
        lid = lid_.step(lid[0], lid[1], pass.both_eyes, lid_range, dt);
        brow = brow_.step(brow[0], brow[1], pass.both_eyes, brow_range, dt);
    }
    const Pair pair{CoupledExpression{lid[0], brow[0]}, CoupledExpression{lid[1], brow[1]}};
    cache_[pass.pass_id] = pair;
    while (cache_.size() > kCachePasses) cache_.erase(cache_.begin());
    return pair;
}

}  // namespace etvr
