// The Algorithm page: which NEXT model tracks and how, with both eyes live, and its page of advanced settings
// (settings/algo_settings_widget.py, modules/tracking_algorithm_module.py, blink_algo_module.py, next_crop_module.py and
// advanced_tracking_algo_settings_module.py)
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "calibration/overlay_runs.hpp"
#include "pipeline/tracking_controller.hpp"
#include "ui/next_crop_editor.hpp"
#include "ui/page.hpp"
#include "ui/settings_common.hpp"

namespace etvr {

// Everything passed by reference must outlive these pages. The advanced page's id: "algo_advanced"
class AlgoPage final : public Page {
public:
    AlgoPage(AppContext app, TrackingController& tracking, OverlayRuns& runs, settings::Restart restart = {});

    const std::string& title() const override;
    PageStyle style() const override;
    void on_show() override;
    void on_hide() override { form_.flush(); }
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;

private:
    struct EyeView {
        EyeId id;
        std::optional<EyePreview> shown;  // the newest one
        uint64_t version = 0;
    };

    void tracking_section(cui_ctx* ctx);
    void next_options(cui_ctx* ctx);
    void blink_section(cui_ctx* ctx);
    void preview_section(cui_ctx* ctx);
    void eye_preview(cui_ctx* ctx, EyeView& eye);

    AppContext app_;
    TrackingController& tracking_;
    OverlayRuns& runs_;
    settings::SettingsForm form_;
    settings::Restart restart_;
    std::array<EyeView, 2> eyes_{EyeView{EyeId::Left}, EyeView{EyeId::Right}};
    double redo_until_ = 0;  // the Redo button says "Restarting" until then
};

class AlgoAdvancedPage final : public settings::AdvancedPage {
public:
    AlgoAdvancedPage(AppContext app, TrackingController& tracking, settings::Restart restart = {});

    PageStyle style() const override;
    void on_hide() override;

private:
    void content(cui_ctx* ctx) override;
    void footer(cui_ctx* ctx) override;
    void tracking_section(cui_ctx* ctx);
    void blink_section(cui_ctx* ctx);
    void eyelid_column(cui_ctx* ctx, EyeId eye);
    void ransac_section(cui_ctx* ctx);

    TrackingController& tracking_;
    NextCropEditor crop_;
};

}  // namespace etvr
