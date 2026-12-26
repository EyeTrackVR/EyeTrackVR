// The Tracking page: camera sources on the left, both eyes with calibration and recentering on the right
// (the tracking tab of eyetrackapp.py, and tracking_actions.py)
#pragma once
#include <array>
#include <functional>
#include <memory>
#include <string>

#include "calibration/calibration_actions.hpp"
#include "pipeline/tracking_controller.hpp"
#include "ui/eye_panel.hpp"
#include "ui/page.hpp"

namespace etvr {

class FacePanel;
class SettingsAdvancedPage;

// Its setup button shows the page "wizard". Whoever changes the page applies the source fields then (TrackingController)
class TrackingPage final : public Page {
public:
    static constexpr float kRefreshHz = 30;

    // tracking, actions and face must outlive this. setup_paused: the wizard waits to be continued, so its button says that and
    // stands out. face: null while face tracking is off
    TrackingPage(AppContext app, TrackingController& tracking, CalibrationActions& actions, SettingsAdvancedPage& advanced,
                 std::function<bool()> setup_paused = {}, FacePanel* face = nullptr);
    ~TrackingPage() override;

    const std::string& title() const override;
    PageStyle style() const override;
    void frame(cui_ctx* ctx) override;
    void on_hide() override;

private:
    struct Life;  // what a scan's result may still touch: it ends with the page

    void sidebar(cui_ctx* ctx);
    void source_field(cui_ctx* ctx, EyeId eye, const char* label_key, const char* tooltip_key, bool enabled);
    void source_buttons(cui_ctx* ctx);
    void action_buttons(cui_ctx* ctx);
    void connect();
    void eyes(cui_ctx* ctx, float width, float height);
    void scan();

    AppContext app_;
    TrackingController& tracking_;
    CalibrationActions& actions_;
    SettingsAdvancedPage& advanced_;
    std::function<bool()> setup_paused_;
    FacePanel* const face_;
    std::array<EyePanel, 2> panels_;  // left, right: as on the screen
    bool live_ = true;                // the window has the keyboard. Without it the pictures stand still
    std::function<void()> action_;    // what a button does: at the end of the frame, since it may throw or change the page's state
    std::shared_ptr<Life> life_;
};

}  // namespace etvr
