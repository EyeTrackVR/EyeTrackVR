// The setup wizard's camera step: finds the cameras and proposes which one sees which eye
#pragma once
#include <cui/cui.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/config.hpp"
#include "pipeline/capture_sources.hpp"
#include "pipeline/tracking_controller.hpp"

namespace etvr {

class WizardCameras {
public:
    static constexpr double kScanWatchdogS = 20;  // a scan that never reports back must not leave Rescan disabled for good

    // Both must outlive this
    WizardCameras(ConfigStore& config, TrackingController& tracking, bool psvr2_supported);
    WizardCameras(const WizardCameras&) = delete;

    // The step opens. Scans when the headset is another one than last time
    void enter(const std::string& headset);
    void frame(cui_ctx* ctx);

    // A camera is chosen for one eye at least
    bool can_apply() const;
    // For the left and the right eye
    std::pair<CaptureSource, CaptureSource> selected() const;
    // How the lists name a stored source
    std::string label_for(const CaptureSource& source) const;

private:
    struct Fields {
        std::string left, right;
        bool operator==(const Fields&) const = default;
    };

    bool one_camera() const { return mode_ == "bigscreen"; }  // for both eyes
    Fields typed() const;                                     // without the white space around them
    std::pair<CaptureSource, CaptureSource> saved_sources() const;
    std::string value_for(std::string_view text) const;
    void rescan();
    void on_scan(int scan, const SourceMap& found, bool done);
    void end_scan();
    void autofill();
    void swap();
    void follow_language();
    std::vector<std::string> choices() const;
    std::string add_label(const CaptureSource& source);

    void status_row(cui_ctx* ctx);
    void fields(cui_ctx* ctx);

    ConfigStore& config_;
    TrackingController& tracking_;
    bool psvr2_supported_;
    std::string headset_, mode_;  // mode_: app_mode(headset_)
    std::string scanned_headset_;  // the last scan was for this one
    int scan_ = 0;                // of the scan that counts
    bool scanning_ = false;
    std::vector<FoundSource> found_;
    std::vector<std::pair<std::string, std::string>> values_;  // label -> capture source text, in the order learned
    Fields fields_;
    std::optional<Fields> autofilled_;
    bool guessed_ = false;
    std::string not_used_;  // as the fields say it
    std::shared_ptr<int> alive_ = std::make_shared<int>();  // late results check it
};

}  // namespace etvr
