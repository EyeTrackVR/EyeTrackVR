#include "ui/tracking_device_picker.hpp"

#include <thread>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "ui/dialogs.hpp"
#include "ui/widgets.hpp"

namespace etvr {
namespace {

const log::Logger logger("tracking_device");

const char* label(TrackingDevice device) {
    switch (device) {
        case TrackingDevice::Gpu: return "settings_general.tracking_device_gpu";
        case TrackingDevice::OpenVino: return "settings_general.tracking_device_openvino";
        default: return "settings_general.tracking_device_auto";
    }
}

}  // namespace

struct TrackingDevicePicker::Download {
    Event cancel;
    int percent = 0;  // UI thread
    std::thread thread;
};

TrackingDevicePicker::TrackingDevicePicker(AppContext app, settings::SettingsForm& form,
                                           settings::Restart restart, TrackingDevicePickerDeps deps)
    : app_(app), form_(form), restart_(std::move(restart)), deps_(std::move(deps)) {}

TrackingDevicePicker::~TrackingDevicePicker() {
    if (!download_) return;
    download_->cancel.set();
    download_->thread.join();
}

void TrackingDevicePicker::frame(cui_ctx* ctx) {
    const ConfigPtr config = app_.config.get();
    const Settings& now = config->settings;
    const TrackingDevice shown = download_ ? TrackingDevice::OpenVino : tracking_device_of(now.gui_tracking_device);
    int index = 0;
    std::vector<std::string> names;
    for (const TrackingDevice device : deps_.devices) {
        if (device == shown && (device != TrackingDevice::OpenVino || download_ || deps_.installed()))
            index = static_cast<int>(names.size());
        names.push_back(tr(label(device)));
        if (device == TrackingDevice::Automatic) names.emplace_back("CPU");
    }
    if (!download_ && !now.gui_use_gpu) index = 1;
    const std::string& tip = tr("preferences.hardware_tip");
    const auto field = settings::option(ctx, tr("settings_general.tracking_device"), tip);
    if (ui::select(ctx, "tracking device", names, index, {.enabled = !download_, .tooltip = tip})) {
        if (index == 1) {
            form_.flush();
            app_.config.update({{"gui_use_gpu", false}}, true);  // keep the provider for the next time
        } else {
            pick(deps_.devices[static_cast<size_t>(index == 0 ? 0 : index - 1)]);
        }
    }
    if (download_) ui::text(ctx, tr("update.downloading", {{"percent", std::to_string(download_->percent)}}));
}

void TrackingDevicePicker::pick(TrackingDevice device) {
    if (device != TrackingDevice::OpenVino || deps_.installed()) return apply(device);
    const uint64_t size = openvino::release() ? openvino::release()->size : 0;
    dialogs::ask_yes_no(tr("settings_general.openvino_download_title"),
                        tr("settings_general.openvino_download_note", {{"size", std::to_string((size + 999'999) / 1'000'000)}}),
                        [this](bool yes) {
                            if (yes && !download_) download();
                        });
}

void TrackingDevicePicker::download() {
    download_ = std::make_shared<Download>();
    // What the thread posts is dropped once this object is gone, or has another download
    const std::weak_ptr<Download> running = download_;
    const auto post = [this, running](std::function<void(Download&)> work) {
        ui_thread::post([this, running, work = std::move(work)] {
            if (const auto current = running.lock(); current && current == download_) work(*current);
        });
    };
    download_->thread = std::thread([this, post, &cancel = download_->cancel, install = deps_.install] {
        log::set_thread_name("OpenVINO download");
        bool done = false;
        try {
            int last = 0;
            install(cancel, [&](uint64_t bytes, uint64_t total) {
                const int percent = total ? static_cast<int>(bytes * 100 / total) : 0;
                if (percent == last) return;
                last = percent;
                post([percent](Download& download) { download.percent = percent; });
            });
            done = true;
        } catch (const std::exception& e) {
            logger.warning("Could not download OpenVINO: {}", e.what());
        }
        post([this, done](Download& download) {
            download.thread.join();
            download_.reset();
            if (done) apply(TrackingDevice::OpenVino);
            else dialogs::show_message(tr("settings_general.openvino_download_title"), tr("settings_general.openvino_download_failed"));
        });
    });
}

void TrackingDevicePicker::apply(TrackingDevice device) {
    form_.flush();
    const Json changes{{"gui_use_gpu", true}, {"gui_tracking_device", kTrackingDevices[static_cast<size_t>(device)]}};
    // Models reload live when gui_use_gpu changes. Only the provider is fixed at startup.
    if (device == tracking_device())
        app_.config.update(changes, true);
    else
        settings::change_and_restart(app_, changes, "settings_general.gpu_drawing_restart_title",
                                     "settings_general.gpu_drawing_restart_note", restart_);
}

}  // namespace etvr
