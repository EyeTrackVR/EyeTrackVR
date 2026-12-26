// Model, gaze and smoothing with live previews for both eyes.
#pragma once
#include <array>

#include "calibration/overlay_runs.hpp"
#include "ui/eye_panel.hpp"
#include "ui/settings_common.hpp"

namespace etvr {

class SettingsAdvancedPage;

class AlgoPage final : public Page {
public:
    AlgoPage(AppContext app, TrackingController& tracking, OverlayRuns& runs, SettingsAdvancedPage& advanced);

    const std::string& title() const override;
    PageStyle style() const override;
    void on_show() override;
    void on_hide() override { form_.flush(); }
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    void next_options(cui_ctx* ctx);
    void preview_section(cui_ctx* ctx, bool next);

    TrackingController& tracking_;
    OverlayRuns& runs_;
    SettingsAdvancedPage& advanced_;
    settings::SettingsForm form_;
    std::array<EyePanel, 2> eyes_;
    bool live_ = true;
};

}  // namespace etvr
