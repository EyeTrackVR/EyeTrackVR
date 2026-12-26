// The choice of what the tracking models run on, with the download that OpenVINO takes. Part of the Advanced settings
#pragma once
#include <cui/cui.h>

#include <functional>
#include <memory>
#include <vector>

#include "core/config.hpp"
#include "trackers/tracking_device.hpp"
#include "ui/settings_common.hpp"

namespace etvr {

struct TrackingDevicePickerDeps {
    std::vector<TrackingDevice> devices = available_tracking_devices();
    std::function<bool()> installed = [] { return !openvino::installed().empty(); };
    // Blocks, throws; on a thread of its own
    std::function<void(const Event& cancel, const pinned::Progress& progress)> install = [](const Event& cancel, const pinned::Progress& progress) {
        pinned::install(openvino::release().value(), openvino::home(), cancel, progress);
    };
};

// UI thread only
class TrackingDevicePicker {
public:
    TrackingDevicePicker(AppContext app, settings::SettingsForm& form, settings::Restart restart, TrackingDevicePickerDeps deps = {});
    ~TrackingDevicePicker();  // stops a download
    TrackingDevicePicker(const TrackingDevicePicker&) = delete;

    void frame(cui_ctx* ctx);

private:
    struct Download;

    void pick(TrackingDevice device);
    void download();
    void apply(TrackingDevice device);

    AppContext app_;
    settings::SettingsForm& form_;
    const settings::Restart restart_;
    const TrackingDevicePickerDeps deps_;
    std::shared_ptr<Download> download_;  // null: none runs
};

}  // namespace etvr
