// The setup wizard: language, headset, cameras, rotation, foveated rendering, done (setup_wizard.py)
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "camera/psvr2_toolkit.hpp"
#include "core/i18n.hpp"
#include "pipeline/tracking_controller.hpp"
#include "ui/confetti.hpp"
#include "ui/page.hpp"
#include "ui/wizard_cameras.hpp"
#include "ui/wizard_foveation.hpp"
#include "ui/wizard_rotate.hpp"

namespace etvr {

enum class WizardStep { Language, Headset, Cameras, Rotate, Foveation, Done };
inline constexpr int kWizardSteps = 6;

struct WizardDeps {
    WizardFoveationDeps foveation;
    bool psvr2_supported = psvr2::supported();
};

// Opens at step 1. Another page opened meanwhile only pauses it: shown again, it goes on at the same step. Finishing or
// skipping stores gui_setup_wizard_done and shows the Tracking page; after that it starts over
class WizardPage final : public Page {
public:
    static constexpr float kRefreshHz = 30;  // of the live pictures

    // tracking and dfr must outlive this
    WizardPage(const AppContext& app, TrackingController& tracking, DfrController& dfr, WizardDeps deps = {});
    ~WizardPage() override;

    const std::string& title() const override { return tr("wizard.title"); }
    PageStyle style() const override;
    void on_show() override;
    void on_hide() override;
    void frame(cui_ctx* ctx) override;

    // Setup waits to be continued: the Tracking page's button then says wizard.continue_btn and stands out
    bool paused() const { return run_ && paused_; }
    std::optional<WizardStep> step() const { return run_ ? std::optional(run_->step) : std::nullopt; }

private:
    // One walk through setup
    struct Run {
        Run(ConfigStore& config, TrackingController& tracking, bool psvr2_supported);

        WizardStep step = WizardStep::Language;
        std::vector<i18n::Language> languages;
        std::vector<std::string_view> headsets;
        std::string headset;  // the choice; the setup mode follows with Next
        WizardCameras cameras;
        WizardRotate rotate;
        Confetti confetti;
    };
    enum class Action { None, Skip, Back, Next };

    void show_step(WizardStep step);
    void next();
    void back();
    void end();
    bool bigscreen_mode() const;
    bool quest_tracks() const;
    bool skipped(WizardStep step) const;
    void pick_language(const std::string& code);

    void header(cui_ctx* ctx);
    void body(cui_ctx* ctx);
    Action footer(cui_ctx* ctx);
    void language_step(cui_ctx* ctx);
    void headset_step(cui_ctx* ctx);
    void done_step(cui_ctx* ctx);

    AppContext app_;
    TrackingController& tracking_;
    bool psvr2_supported_;
    WizardFoveation foveation_;  // outlives a run: an install goes on
    std::unique_ptr<Run> run_;
    bool paused_ = false;
    std::shared_ptr<int> alive_ = std::make_shared<int>();  // posted work checks it
};

}  // namespace etvr
