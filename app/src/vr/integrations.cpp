#include "vr/integrations.hpp"

#include <memory>

#include "platform/login_autostart.hpp"
#include "vr/anticheat_guard.hpp"
#include "vr/foveation_support.hpp"
#include "vr/openxr_layer_registration.hpp"
#include "vr/steamvr_driver_registration.hpp"

namespace etvr {

void add_vr_integrations(OscHooks& hooks) {
    const auto guard = std::make_shared<LayerGuard>();
    hooks.foveation_supported = foveation_support::supported;
    hooks.sync_integrations = [guard](bool enabled) {
        steamvr_driver::sync_quietly(enabled);
        // The layer, unless an Easy Anti-Cheat game runs
        guard->set_wanted(enabled);
    };
    hooks.close_integrations = [guard] { guard->close(); };
}

void unregister_integrations() {
    steamvr_driver::sync_quietly(false);
    openxr_layer::sync_quietly(false);
    login_autostart::set_enabled(false);
}

}  // namespace etvr
