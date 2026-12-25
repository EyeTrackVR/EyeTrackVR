// Ties the SteamVR driver, the OpenXR layer and its anti-cheat guard to the OSC manager, which must not know them
// (OSCManager._sync_integrations in osc/osc.py)
#pragma once
#include "osc/osc.hpp"

namespace etvr {

// Sets foveation_supported, sync_integrations and close_integrations; the hooks own the LayerGuard. Leaves the others
void add_vr_integrations(OscHooks& hooks);

// The app's argument the uninstallers use
inline constexpr const char* kUnregisterIntegrationsArg = "--unregister-integrations";
// Removes the driver registration, the layer and the start at sign-in. Logs failures. For a process with that argument
void unregister_integrations();

}  // namespace etvr
