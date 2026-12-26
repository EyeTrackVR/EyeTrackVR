#include "trackers/tracking_device.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

#if defined(_M_X64)
#include <intrin.h>
#elif defined(__x86_64__)
#include <cpuid.h>
#endif

#include "platform/os.hpp"

namespace etvr {
namespace {

std::atomic<TrackingDevice> wanted{TrackingDevice::Automatic};

bool has_intel_cpu() {
#if defined(_M_X64)
    int registers[4];
    __cpuid(registers, 0);
    const int vendor[] = {registers[1], registers[3], registers[2]};
#elif defined(__x86_64__)
    unsigned highest = 0, vendor[3] = {};
    if (!__get_cpuid(0, &highest, &vendor[0], &vendor[2], &vendor[1])) return false;
#else
    const char vendor[13] = "";
#endif
    return std::memcmp(vendor, "GenuineIntel", 12) == 0;
}

}  // namespace

TrackingDevice tracking_device_of(std::string_view setting) {
    const auto found = std::find(kTrackingDevices.begin(), kTrackingDevices.end(), setting);
    return found == kTrackingDevices.end() ? TrackingDevice::Automatic : static_cast<TrackingDevice>(found - kTrackingDevices.begin());
}

const std::vector<TrackingDevice>& available_tracking_devices() {
    static const std::vector<TrackingDevice> devices = [] {
        std::vector<TrackingDevice> all{TrackingDevice::Automatic};
        if (os::kIsWindows || !gpu_plugin().empty()) all.push_back(TrackingDevice::Gpu);
        if (openvino::release()) all.push_back(TrackingDevice::OpenVino);
        return all;
    }();
    return devices;
}

void set_tracking_device(TrackingDevice device) {
    const auto& devices = available_tracking_devices();
    const bool works = std::find(devices.begin(), devices.end(), device) != devices.end() &&
                       (device != TrackingDevice::OpenVino || !openvino::installed().empty());
    wanted = works ? device : TrackingDevice::Automatic;
}
TrackingDevice tracking_device() { return wanted; }

namespace openvino {

const std::optional<pinned::Release>& release() {
    // To update: take the wheels of https://pypi.org/project/onnxruntime-ep-openvino, which are ZIPs, for a version that takes the
    // ONNX Runtime of cmake/OnnxRuntime.cmake
    static const std::optional<pinned::Release> found = [] {
        std::optional<pinned::Release> made;
        if (!has_intel_cpu() || os::kIsMac) return made;
        const std::string packages = "https://files.pythonhosted.org/packages/";
        if (os::kIsWindows)
            made = {"openvino-1.9.0-windows",
                    packages + "56/6f/b841c536a08957bbad08690eb96de434cb2f73d0aa23a11cb9a394aea290/"
                               "onnxruntime_ep_openvino-1.9.0-py3-none-win_amd64.whl",
                    "b972a7f4f8fe1221b51aab8b4caf05b64a88e281e78455357b116eae0d44ddd2", 77716817,
                    "onnxruntime_ep_openvino/onnxruntime_providers_openvino_plugin.dll"};
        else
            made = {"openvino-1.9.0-linux",
                    packages + "d8/01/456c195870a76af4e035046042910b4974d52ea5a8fb268765eea14e1766/"
                               "onnxruntime_ep_openvino-1.9.0-py3-none-manylinux_2_28_x86_64.whl",
                    "dc354a128868312a98bce8adf2540b8eb4c40190f307d55f2227d8979b28bc40", 53313683,
                    "onnxruntime_ep_openvino/libonnxruntime_providers_openvino_plugin.so"};
        return made;
    }();
    return found;
}

paths::fs::path home() { return pinned::data_home() / "openvino"; }

paths::fs::path installed() { return release() ? pinned::installed(*release(), home()) : paths::fs::path(); }

}  // namespace openvino

paths::fs::path gpu_plugin() {
    if (const std::string other = paths::env("ETVR_GPU_PLUGIN"); !other.empty()) return paths::from_utf8(other);
    if (!os::kIsLinux) return {};
    const paths::fs::path file = paths::exe_dir() / "lib" / "libonnxruntime_providers_webgpu.so";
    std::error_code ec;
    return paths::fs::is_regular_file(file, ec) ? file : paths::fs::path();
}

}  // namespace etvr
