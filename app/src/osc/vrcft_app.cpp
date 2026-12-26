#include "osc/vrcft_app.hpp"

#include <system_error>

#include <nlohmann/json.hpp>

#include "platform/os.hpp"
#include "platform/process.hpp"

namespace etvr::vrcft_app {

bool process_running(std::string_view name) { return process::running(name).value_or(os::kIsWindows); }

const Json& output_settings() {
    // v2 parameters to the ETVR module, which hands them to VRCFaceTracking
    static const Json settings = {
        {"gui_pyvrcft", false},     {"gui_vrc_native", false}, {"gui_osc_vrcft_v1", false},
        {"gui_osc_vrcft_v2", true}, {"gui_use_module", true},
    };
    return settings;
}

bool should_offer(const Settings& settings, const ProcessCheck& running) {
    return settings.gui_pyvrcft && settings.gui_vrcft_offer && running(kProcessName);
}

bool module_missing(const paths::fs::path& app_data) {
    std::error_code error;
    const paths::fs::path libs = app_data / kProcessName / "CustomLibs";
    if (app_data.empty() || !paths::fs::is_directory(libs, error)) return false;
    // Installed by hand: in the folder itself; from VRCFaceTracking's list: in a folder of its own
    if (paths::fs::exists(libs / kModuleDll, error)) return false;
    const paths::fs::directory_iterator end;
    for (paths::fs::directory_iterator entry(libs, error); !error && entry != end; entry.increment(error)) {
        if (std::error_code ignored; paths::fs::exists(entry->path() / kModuleDll, ignored)) return false;
    }
    return true;
}

}  // namespace etvr::vrcft_app
