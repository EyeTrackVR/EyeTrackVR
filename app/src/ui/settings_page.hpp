// The Settings page and its Advanced page: general, smoothing, OSC and foveated rendering (settings/general_settings_widget.py
// and the modules it lists)
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "core/i18n.hpp"
#include "osc/osc.hpp"
#include "ui/dfr_panel.hpp"
#include "ui/page.hpp"
#include "ui/settings_common.hpp"
#include "vr/foveation_support.hpp"

namespace etvr {

struct SettingsPageDeps {
    settings::Restart restart;  // empty: settings::restart_with()
    // The foveated rendering section is left out where it can do nothing (a Steam Frame, macOS)
    bool foveation = foveation_support::supported();
    DfrPanelDeps dfr = {};
};

class SettingsPage final : public Page {
public:
    static constexpr const char* kId = "settings";

    SettingsPage(AppContext app, const OscManager& osc, DfrController& dfr, SettingsPageDeps deps = {});

    const std::string& title() const override { return tr("nav.settings"); }
    PageStyle style() const override;
    void on_show() override;
    void on_hide() override { form_.flush(); }
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    void general(cui_ctx* ctx);
    void language(cui_ctx* ctx);
    void smoothing(cui_ctx* ctx);
    void osc(cui_ctx* ctx);
    void foveation(cui_ctx* ctx);

    AppContext app_;
    const OscManager& osc_;
    const settings::Restart restart_;
    const bool foveation_;
    const std::vector<i18n::Language> languages_ = i18n::available_languages();
    settings::SettingsForm form_;
    DfrPanel dfr_;  // uses form_
};

class SettingsAdvancedPage final : public settings::AdvancedPage {
public:
    static constexpr const char* kId = "settings_advanced";

    explicit SettingsAdvancedPage(AppContext app, settings::Restart restart = {});

private:
    void content(cui_ctx* ctx) override;
    void general(cui_ctx* ctx);
    void smoothing(cui_ctx* ctx);
    void osc(cui_ctx* ctx);
    void osc_addresses(cui_ctx* ctx);
};

}  // namespace etvr
