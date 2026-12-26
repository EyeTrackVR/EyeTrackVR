// Everyday app, output, game and update preferences.
#pragma once
#include <vector>

#include "core/i18n.hpp"
#include "osc/osc.hpp"
#include "ui/settings_common.hpp"

namespace etvr {

class SettingsAdvancedPage;

class SettingsPage final : public Page {
public:
    SettingsPage(AppContext app, const OscManager& osc, SettingsAdvancedPage& advanced);

    const std::string& title() const override { return tr("nav.settings"); }
    PageStyle style() const override;
    void on_hide() override { form_.flush(); }
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    void general(cui_ctx* ctx);
    void colors(cui_ctx* ctx);
    void output(cui_ctx* ctx);
    void updates(cui_ctx* ctx);

    AppContext app_;
    const OscManager& osc_;
    SettingsAdvancedPage& advanced_;
    const std::vector<i18n::Language> languages_ = i18n::available_languages();
    settings::SettingsForm form_;
};

}  // namespace etvr
