// Shared by Settings, Algorithms and the LEAP crop shortcut on Tracking.
#pragma once
#include <array>
#include <optional>
#include <string>

#include "core/i18n.hpp"
#include "ui/dfr_panel.hpp"
#include "ui/eye_panel.hpp"
#include "ui/face_panel.hpp"
#include "ui/next_crop_editor.hpp"
#include "ui/settings_common.hpp"
#include "ui/tracking_device_picker.hpp"
#include "vr/foveation_support.hpp"

namespace etvr {

struct SettingsPageDeps {
    settings::Restart restart;
    bool steamvr = !os::kIsMac;
    bool foveation = foveation_support::supported();
    DfrPanelDeps dfr;
    TrackingDevicePickerDeps device;
    FacePanel* face = nullptr;  // must outlive the page. Null while face tracking is off
};

class SettingsAdvancedPage final : public Page {
public:
    static constexpr const char* kId = "settings_advanced";
    enum class Group { None, Tracking, Camera, Eyelids, Connection, Foveation, App };

    SettingsAdvancedPage(AppContext app, TrackingController& tracking, OscQueue& queue, DfrController& dfr, SettingsPageDeps deps = {});

    const std::string& title() const override { return tr("settings_base.advanced_page_title"); }
    PageStyle style() const override;
    void frame(cui_ctx* ctx) override;
    void bottom_row(cui_ctx* ctx) override;
    void on_hide() override { select(Group::None); }
    void open(Group group = Group::None);
    void open_button(cui_ctx* ctx);
    bool steamvr() const { return steamvr_; }
    bool foveation() const { return foveation_; }
    const settings::Restart& restart() const { return restart_; }

private:
    void select(Group group);
    void tracking(cui_ctx* ctx);
    void camera(cui_ctx* ctx);
    void eyelids(cui_ctx* ctx);
    void eyelid_column(cui_ctx* ctx, EyeId eye);
    void recalibrate(cui_ctx* ctx);
    void connection(cui_ctx* ctx);
    void application(cui_ctx* ctx);

    AppContext app_;
    TrackingController& tracking_;
    const settings::Restart restart_;
    const bool steamvr_, foveation_;
    settings::SettingsForm form_;
    TrackingDevicePicker device_;
    DfrPanel dfr_;
    NextCropEditor crop_;
    FacePanel* const face_;
    std::array<EyePanel, 2> leap_;
    std::optional<EyeId> crop_eye_;
    Group open_ = Group::None;
    bool reveal_expanded_ = false;
    bool reveal_ = false;
    double redo_until_ = 0;
};

}  // namespace etvr
