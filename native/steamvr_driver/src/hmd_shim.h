// Catches the headset as its own driver registers it
#pragma once

#include <cstdint>
#include <functional>

#include <openvr_driver.h>

namespace etvr::shim {

    // Called on the HMD's driver thread right after the HMD's own Activate() succeeds
    using HmdActivated = std::function<void(uint32_t deviceIndex)>;
    using HmdDeactivated = std::function<void()>;

    // Patch IVRServerDriverHost::TrackedDeviceAdded
    bool install(vr::IVRServerDriverHost* host, HmdActivated onActivated, HmdDeactivated onDeactivated);
    void uninstall();

} // namespace etvr::shim
