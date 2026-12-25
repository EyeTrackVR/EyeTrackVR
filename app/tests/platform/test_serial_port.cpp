#include "doctest.h"
#include "platform/serial_port.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <system_error>

#include "core/clock.hpp"
#include "platform/private_files.hpp"
#endif

using namespace etvr;

TEST_CASE("the USB ids in a Windows hardware id") {
    const auto ids = [](const char* text) {
        serial::PortInfo info;
        serial::parse_hardware_id(text, info);
        return std::pair(info.vid.value_or(-1), info.pid.value_or(-1));
    };
    CHECK(ids("USB\\VID_303A&PID_1001&MI_00\\6&2A3B&0&0000") == std::pair(0x303A, 0x1001));
    CHECK(ids("usb\\vid_1a86&pid_55d4\\5970012345") == std::pair(0x1A86, 0x55D4));
    CHECK(ids("FTDIBUS\\VID_0403+PID_6001+A50285BIA\\0000") == std::pair(0x0403, 0x6001));
    CHECK(ids("ACPI\\PNP0501\\1") == std::pair(-1, -1));
    CHECK(ids("USB\\VID_30") == std::pair(0x30, -1));
}

#if !defined(_WIN32)

namespace {

namespace fs = std::filesystem;

// A pseudo terminal stands in for the tracker: the test holds the device's end
struct FakeDevice {
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    std::string name;
    FakeDevice() {
        REQUIRE(fd >= 0);
        REQUIRE(grantpt(fd) == 0);
        REQUIRE(unlockpt(fd) == 0);
        name = ptsname(fd);
    }
    ~FakeDevice() { unplug(); }
    void unplug() {
        if (fd >= 0) close(fd);
        fd = -1;
    }
    void send(const std::string& bytes) { REQUIRE(write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size())); }
};

serial::PortOptions options(bool exclusive = false) {
    serial::PortOptions o;
    o.baud = 115200;
    o.read_timeout_s = 0.1;
    o.exclusive = exclusive;
    return o;
}

size_t wait_for_bytes(serial::Port& port, size_t count) {
    for (int i = 0; i < 200 && port.available() < count; i++) sleep_s(0.005);
    return port.available();
}

}  // namespace

TEST_CASE("reading a serial port") {
    FakeDevice device;
    const auto port = serial::open_port(device.name, options());
    CHECK(port->device() == device.name);
    CHECK(port->available() == 0);

    // Bytes a terminal would change or act on come through as they are
    const std::string raw("\xFF\xD8\xFF\r\n\x03\x04\x11\x13\x1A\0\x7F", 12);
    device.send(raw);
    CHECK(wait_for_bytes(*port, raw.size()) == raw.size());
    std::string got(64, ' ');
    double start = now_s();
    got.resize(port->read(got.data(), raw.size()));
    CHECK(got == raw);
    CHECK(now_s() - start < 0.09);  // all there: no waiting

    device.send("abc");
    got.assign(64, ' ');
    start = now_s();
    got.resize(port->read(got.data(), got.size()));
    CHECK(got == "abc");
    CHECK(now_s() - start >= 0.09);

    device.send("old");
    wait_for_bytes(*port, 3);
    port->discard_input();
    CHECK(port->available() == 0);
}

TEST_CASE("an unplugged serial port throws") {
    FakeDevice device;
    const auto port = serial::open_port(device.name, options());
    device.unplug();
    char byte;
    CHECK_THROWS_AS(port->available(), std::system_error);
    CHECK_THROWS_AS(port->read(&byte, 1), std::system_error);
}

TEST_CASE("serial ports that can't be opened") {
    try {
        serial::open_port("/dev/ttyDoesNotExist", options());
        FAIL("opened");
    } catch (const std::system_error& error) {
        CHECK(error.code() == std::errc::no_such_file_or_directory);
    }
    FakeDevice device;
    const auto first = serial::open_port(device.name, options(true));
    try {
        serial::open_port(device.name, options(true));
        FAIL("opened twice");
    } catch (const std::system_error& error) {
        CHECK(error.code() == std::errc::device_or_resource_busy);
    }
}

#if defined(__linux__)
TEST_CASE("any baud rate") {
    FakeDevice device;
    serial::PortOptions fast = options();
    for (const int baud : {3'000'000, 2'345'678}) {
        fast.baud = baud;
        CHECK_NOTHROW(serial::open_port(device.name, fast));
    }
}
#endif

TEST_CASE("Linux' serial ports from /sys") {
    const private_files::TempDir root("etvr-serial-");
    const fs::path dev = root.path() / "dev", sys = root.path() / "sys";
    fs::create_directories(dev);
    fs::create_directories(sys / "class/tty");
    for (const char* bus : {"usb", "usb-serial", "platform", "pnp", "serial-base"}) fs::create_directories(sys / "bus" / bus);
    const auto file = [](const fs::path& path, const char* text) {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << text << "\n";
    };
    const auto device = [&](const fs::path& path, const char* bus) {
        fs::create_directories(sys / path);
        fs::create_directory_symlink(sys / "bus" / bus, sys / path / "subsystem");
    };
    const auto port = [&](const char* name, const char* path) {
        file(dev / name, "");
        fs::create_directories(sys / "class/tty" / name);
        fs::create_directory_symlink(sys / path, sys / "class/tty" / name / "device");
    };
    device("devices/usb1/1-2/1-2:1.0", "usb");
    file(sys / "devices/usb1/1-2/idVendor", "303a");
    file(sys / "devices/usb1/1-2/idProduct", "1001");
    file(sys / "devices/usb1/1-2/product", "EyeTrackVR Tracker");
    port("ttyACM0", "devices/usb1/1-2/1-2:1.0");
    device("devices/usb1/1-3/1-3:1.0/ttyUSB0", "usb-serial");
    file(sys / "devices/usb1/1-3/idVendor", "1a86");
    file(sys / "devices/usb1/1-3/idProduct", "7523");
    file(sys / "devices/usb1/1-3/product", "USB Serial");
    file(sys / "devices/usb1/1-3/1-3:1.0/interface", "UART");
    port("ttyUSB0", "devices/usb1/1-3/1-3:1.0/ttyUSB0");
    device("devices/platform/serial8250", "platform");
    port("ttyS1", "devices/platform/serial8250");
    device("devices/platform/serial8250/serial8250:0", "serial-base");
    device("devices/platform/serial8250/serial8250:0/serial8250:0.2", "serial-base");
    port("ttyS2", "devices/platform/serial8250/serial8250:0/serial8250:0.2");
    device("devices/pnp0/00:01", "pnp");
    port("ttyS0", "devices/pnp0/00:01");
    file(dev / "tty0", "");

    const auto ports = serial::list_linux_ports(dev, sys);
    REQUIRE(ports.size() == 3);
    CHECK(ports[0].device == (dev / "ttyS0").string());
    CHECK(!ports[0].vid);
    CHECK(ports[0].description == "ttyS0");
    CHECK(ports[1].device == (dev / "ttyUSB0").string());
    CHECK(ports[1].vid == 0x1a86);
    CHECK(ports[1].pid == 0x7523);
    CHECK(ports[1].description == "USB Serial - UART");
    CHECK(ports[2].device == (dev / "ttyACM0").string());
    CHECK(ports[2].vid == 0x303a);
    CHECK(ports[2].description == "EyeTrackVR Tracker");
}

#endif
