// The page for the ETVR module inside VRCFaceTracking (settings/vrcft_module_settings.py, modules/vrcft_settings_module.py).
// Only of use, and only shown, with the VRCFT v2 output
#pragma once
#include "osc/osc_message.hpp"
#include "ui/page.hpp"
#include "ui/settings_common.hpp"

namespace etvr {

class VrcftPage final : public Page {
public:
    // Saved changes also go to the module, through queue. It must outlive this
    VrcftPage(AppContext app, OscQueue& queue, settings::Restart restart = {});

    const std::string& title() const override;
    PageStyle style() const override;
    void on_hide() override { form_.flush(); }
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    bool wanted() const { return app_.config.get()->settings.gui_osc_vrcft_v2; }

    AppContext app_;
    settings::SettingsForm form_;
    settings::Restart restart_;
};

}  // namespace etvr
