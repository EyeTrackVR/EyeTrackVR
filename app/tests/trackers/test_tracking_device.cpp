// The choice of what the models run on, and that OpenVINO's download is one for this computer
#include <algorithm>

#include "doctest.h"
#include "trackers/tracking_device.hpp"

using namespace etvr;

TEST_CASE("the setting names a device, and anything else is automatic") {
    CHECK(tracking_device_of("gpu") == TrackingDevice::Gpu);
    CHECK(tracking_device_of("openvino") == TrackingDevice::OpenVino);
    CHECK(tracking_device_of("auto") == TrackingDevice::Automatic);
    CHECK(tracking_device_of("cuda") == TrackingDevice::Automatic);
    CHECK(tracking_device_of("") == TrackingDevice::Automatic);
}

TEST_CASE("only what can work here is offered") {
    const auto& devices = available_tracking_devices();
    CHECK(devices.front() == TrackingDevice::Automatic);
    const bool offered = std::find(devices.begin(), devices.end(), TrackingDevice::OpenVino) != devices.end();
    CHECK(offered == openvino::release().has_value());
    if (!offered) {
        CHECK(openvino::installed().empty());
        return;
    }
    CHECK(openvino::release()->url.starts_with("https://files.pythonhosted.org/packages/"));
    CHECK(openvino::release()->sha256.size() == 64);
}

TEST_CASE("a choice made on another computer is automatic here") {
    if (openvino::installed().empty()) {
        set_tracking_device(TrackingDevice::OpenVino);
        CHECK(tracking_device() == TrackingDevice::Automatic);
    }
    const auto& devices = available_tracking_devices();
    if (std::find(devices.begin(), devices.end(), TrackingDevice::Gpu) == devices.end()) {
        set_tracking_device(TrackingDevice::Gpu);
        CHECK(tracking_device() == TrackingDevice::Automatic);
    }
    set_tracking_device(TrackingDevice::Automatic);
}
