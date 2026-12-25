// Left/right sync of lids and brows on the shared NEXT model: small differences between the eyes are averaged out,
// large ones (a wink, one raised brow) pass (next_eye_coupling.py)
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr {

struct SharedPass;  // next_stereo_model.hpp

inline constexpr int kSyncMax = 100;  // of gui_NEXT_lid_sync and gui_NEXT_brow_sync; the default is kDefaultSync

// Differences up to sync_below are averaged out, from separate_above on they pass. Both 0: off
struct SyncRange {
    double sync_below = 0.0;
    double separate_above = 0.0;
};
SyncRange lid_sync_range(double sync);
SyncRange brow_sync_range(double sync);
// 1: averaged out, 0: left alone
double coupling_weight(double gap, SyncRange range);

// How an eye turns model outputs into calibrated values. Implemented by the pipeline; not changed after publish()
class ExpressionTransform {
public:
    struct Openness {
        double calibrated = 0.0;  // before the user's eyelid tuning
        double tuned = 0.0;
    };
    virtual ~ExpressionTransform() = default;
    virtual Openness openness(double eyelid, double squeeze) const = 0;
    virtual double brow(double eyebrow) const = 0;
};

struct CoupledExpression {
    double openness = 0.0;
    double brow = 0.0;
};

// Shared by the two eye threads. Never blocks for long
class NextExpressionCoupler {
public:
    // Each eye, every frame, before couple()
    void publish(EyeId eye, std::shared_ptr<const ExpressionTransform> transform);
    // This eye's synced values for a pass: the same pair for both eyes, also for the one that asks late.
    // nullopt until both eyes have published
    std::optional<CoupledExpression> couple(EyeId eye, const SharedPass& pass, SyncRange lid, SyncRange brow);
    // How open the other eye is in the pass (tuned). nullopt before it published
    std::optional<double> peer_openness(EyeId eye, const SharedPass& pass) const;

private:
    struct Channel {
        double weight = 0.0;
        double half_gap = 0.0;
        std::array<double, 2> step(double left, double right, bool both, SyncRange range, double dt);
        std::array<double, 2> apply(double left, double right) const;
    };
    using Pair = std::array<CoupledExpression, 2>;  // left, right
    std::optional<Pair> compute(const SharedPass& pass, SyncRange lid, SyncRange brow);

    mutable std::mutex mutex_;
    std::array<std::shared_ptr<const ExpressionTransform>, 2> transforms_;  // left, right
    Channel lid_, brow_;
    std::optional<int64_t> last_pass_;
    std::optional<double> last_ts_;
    std::map<int64_t, Pair> cache_;  // by pass id, the newest few
};

}  // namespace etvr
