// What the tracking models run on when the user allows more than the CPU, and the libraries that takes
#pragma once
#include <array>
#include <optional>
#include <string_view>
#include <vector>

#include "platform/pinned_download.hpp"

namespace etvr {

enum class TrackingDevice {
    Automatic,  // the GPU or the Neural Engine, for each model that is faster there than on the CPU
    Gpu,        // the GPU, also when it is slower
    OpenVino,   // Intel's library, on the fastest of its GPU, NPU and CPU
};
// The values of gui_tracking_device, in that order. Any other one is Automatic
inline constexpr std::array<std::string_view, 3> kTrackingDevices{"auto", "gpu", "openvino"};
TrackingDevice tracking_device_of(std::string_view setting);
// Those that can work on this computer. CPU is a separate switch in the shared file.
const std::vector<TrackingDevice>& available_tracking_devices();

// For all models loaded from then on. The app sets it once, before it loads any. What can't work here, such as a choice made on
// another computer, is Automatic
void set_tracking_device(TrackingDevice device);
TrackingDevice tracking_device();

namespace openvino {
// About 50 MB on Linux and 75 MB on Windows, so only those who choose it download it. nullopt without a build for this computer
const std::optional<pinned::Release>& release();
paths::fs::path home();
// The plugin for ONNX Runtime; "" until it is downloaded
paths::fs::path installed();
}  // namespace openvino

// Linux on x86-64: the plugin for ONNX Runtime that reaches any GPU through Vulkan. ETVR_GPU_PLUGIN overrides it
paths::fs::path gpu_plugin();

}  // namespace etvr
