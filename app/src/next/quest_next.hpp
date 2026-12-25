// The shared NEXT model's coordinator fed by a Quest: the headset runs the model and sends its raw outputs, this PC only
// filters and refines them (quest_next.py)
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "camera/quest_link.hpp"
#include "next/next_stereo_model.hpp"

namespace etvr {

using LatestQuestPass = std::function<std::optional<QuestPass>()>;

// Same threads and calls as its base class. Each new pass of the Quest is one pass here. It shares the base's model
// info, filters, refinement and coupler, so calibration runs on the base's refinement work for it too
class RemoteNextCoordinator : public StereoNextCoordinator {
public:
    explicit RemoteNextCoordinator(const StereoNextCoordinator& base, LatestQuestPass latest = quest_link::latest_pass);

    void submit(EyeId eye, cv::Mat bgr, std::optional<double> capture_ts) override;  // nothing: there is no picture
    bool peer_active(EyeId eye) const override;                                      // always
    bool supports_single_eye() const override;                                       // always
    void set_paired(bool paired) override;                                           // nothing: a pass has both eyes
    // Never runs a model here. Before the first pass both eyes count as absent
    NextEyeOutput run(EyeId eye, double base_cutoff, double base_beta) override;

protected:
    RawPass infer(double now) override;

private:
    void check_model(const std::string& model);

    const LatestQuestPass latest_;
    std::mutex mutex_;  // taken_
    std::optional<QuestPass> taken_;
    std::string model_checked_;  // inference lock
};

// The Quest's coordinator beside base: made once per base, the same one afterwards, and kept alive by it. nullptr for
// no base or one that needs both eyes. The eye threads call it for eyes with an hmd:// source
std::shared_ptr<StereoNextCoordinator> remote_coordinator(const std::shared_ptr<StereoNextCoordinator>& base);

// The Quest runs another model than the one selected here: tracking and Smart Calib will be off. For the UI, any thread
bool quest_model_mismatch();

}  // namespace etvr
