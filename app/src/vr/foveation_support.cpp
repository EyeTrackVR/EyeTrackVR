#include "vr/foveation_support.hpp"

#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "vr/openxr_layer_registration.hpp"
#include "vr/steamvr_driver_registration.hpp"

namespace etvr::foveation_support {

bool supported_on(const Machine& machine) {
    if (machine.windows) return true;
    // A build without either integration has nothing to hand the gaze to
    return machine.linux_pc && (machine.from_source || machine.has_driver || machine.has_layer);
}

bool supported() {
    static const bool yes = [] {
        Machine machine;
        machine.windows = os::kIsWindows;
        machine.linux_pc = os::kIsLinux && !os::is_steam_frame();
        if (machine.linux_pc) {
            machine.from_source = !paths::source_root().empty();
            machine.has_driver = steamvr_driver::bundled_driver_dir().has_value();
            machine.has_layer = openxr_layer::bundled_layer_dir().has_value();
        }
        return supported_on(machine);
    }();
    return yes;
}

bool enabled(const Settings& settings) { return settings.gui_foveation_gaze && supported(); }

bool steamvr_installed() { return steamvr_driver::openvrpaths_file().has_value(); }

std::string other_openxr_runtime() {
    try {
        return other_openxr_runtime(xr_runtime::active_runtime());
    } catch (const std::exception&) {
        return "";
    }
}

std::string other_openxr_runtime(const std::optional<xr_runtime::Runtime>& active) {
    return active && active->exists && active->kind != xr_runtime::Kind::SteamVr ? active->name : "";
}

}  // namespace etvr::foveation_support
