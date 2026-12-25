// Serial ports for USB trackers (pyserial)
#pragma once
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace etvr::serial {

struct PortInfo {
    std::string device;                          // "COM3", "/dev/ttyACM0", "/dev/cu.usbmodem1"
    std::string description;                     // "USB Serial Device (COM3)"; "n/a" when unknown
    std::optional<int> vid, pid;                 // USB ids
};
// The ports of connected devices. Takes some milliseconds. Any thread
std::vector<PortInfo> list_ports();
using PortLister = std::function<std::vector<PortInfo>()>;

// ---- What list_ports() is made of
// "USB\\VID_303A&PID_1001&MI_00\\..." or "FTDIBUS\\VID_0403+PID_6001+..." (Windows). No other device has ids
void parse_hardware_id(std::string_view hardware_id, PortInfo& info);
// Linux: the ports in dev ("/dev") as sys ("/sys") describes them, without built-in ones that aren't there
std::vector<PortInfo> list_linux_ports(const std::filesystem::path& dev, const std::filesystem::path& sys);

struct PortOptions {
    int baud = 3'000'000;
    double read_timeout_s = 0.25;
    bool exclusive = false;   // refuse a port another program has open (Windows always does)
    int buffer_bytes = 0;     // Windows driver buffers, both directions; 0 leaves them alone
};

// An open port: 8 data bits, no parity, 1 stop bit, no flow control. One thread at a time; closed by the destructor.
// Every call throws std::system_error once the device is gone
class Port {
public:
    virtual ~Port() = default;
    virtual const std::string& device() const = 0;
    virtual size_t available() = 0;  // bytes received and not yet read
    // Blocks until size bytes have come or read_timeout_s has passed. Returns how many it put in out
    virtual size_t read(void* out, size_t size) = 0;
    virtual void discard_input() = 0;
};

// Discards nothing. Throws std::system_error (std::errc::permission_denied or device_or_resource_busy: in use)
std::unique_ptr<Port> open_port(const std::string& device, const PortOptions& options);
using PortOpener = std::function<std::unique_ptr<Port>(const std::string& device, const PortOptions& options)>;

}  // namespace etvr::serial
