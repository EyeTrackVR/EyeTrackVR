#include "next/quest_next.hpp"

#include <atomic>
#include <utility>

#include "core/log.hpp"
#include "core/paths.hpp"

namespace etvr {
namespace {

const log::Logger logger("quest_next");

std::atomic<bool> model_mismatch{false};

}  // namespace

RemoteNextCoordinator::RemoteNextCoordinator(const StereoNextCoordinator& base, LatestQuestPass latest)
    : StereoNextCoordinator(ShareModel{}, base), latest_(std::move(latest)) {}

void RemoteNextCoordinator::submit(EyeId, cv::Mat, std::optional<double>) {}
bool RemoteNextCoordinator::peer_active(EyeId) const { return true; }
bool RemoteNextCoordinator::supports_single_eye() const { return true; }
void RemoteNextCoordinator::set_paired(bool) {}

NextEyeOutput RemoteNextCoordinator::run(EyeId eye, double base_cutoff, double base_beta) {
    {
        std::lock_guard lock(mutex_);
        // Asked in the lock, so the other eye's thread can't put an older pass back
        std::optional<QuestPass> newest = latest_();
        if (newest.has_value() != taken_.has_value() || (newest && newest->seq != taken_->seq)) {
            taken_ = std::move(newest);
            mark_changed();
        }
    }
    return StereoNextCoordinator::run(eye, base_cutoff, base_beta);
}

StereoNextCoordinator::RawPass RemoteNextCoordinator::infer(double) {
    std::optional<QuestPass> taken;
    {
        std::lock_guard lock(mutex_);
        taken = taken_;
    }
    RawPass pass;
    pass.mode = "quest";
    if (!taken) {
        pass.outputs.values.assign(12, 0.0f);
        pass.valid = {false, false};
        return pass;
    }
    check_model(taken->model);
    pass.outputs.values.assign(taken->raw.begin(), taken->raw.end());
    pass.outputs.pupil = taken->pupil;
    pass.valid = {taken->left_valid, taken->right_valid};
    return pass;
}

void RemoteNextCoordinator::check_model(const std::string& model) {
    if (model.empty() || model == model_checked_) return;
    model_checked_ = model;
    const std::string local = paths::to_utf8(paths::from_utf8(info().path).filename());
    model_mismatch = model != local;
    if (model_mismatch) {
        logger.warning(
            "The Quest tracks with {} but this PC has {} selected. Pick the matching NEXT model here or tracking and Smart Calib will "
            "be off.",
            model, local);
    }
}

std::shared_ptr<StereoNextCoordinator> remote_coordinator(const std::shared_ptr<StereoNextCoordinator>& base) {
    if (!base || !base->supports_single_eye()) return nullptr;
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    if (!base->quest_remote_) base->quest_remote_ = std::make_shared<RemoteNextCoordinator>(*base);
    return base->quest_remote_;
}

bool quest_model_mismatch() { return model_mismatch; }

}  // namespace etvr
