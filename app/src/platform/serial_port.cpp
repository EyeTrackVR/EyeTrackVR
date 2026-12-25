#include "platform/serial_port.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <tuple>

namespace etvr::serial {

namespace fs = std::filesystem;

namespace {

std::optional<int> parse_hex(std::string_view text) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    return error == std::errc() && end != text.data() ? std::optional(value) : std::nullopt;
}

std::string upper(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    return out;
}

// The first line of a file in /sys, nullopt when there is no such file
std::optional<std::string> read_line(const fs::path& file) {
    std::ifstream in(file);
    if (!in) return std::nullopt;
    std::string line;
    std::getline(in, line);
    const size_t first = line.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    return line.substr(first, line.find_last_not_of(" \t\r\n") - first + 1);
}

std::string subsystem_of(const fs::path& device) {
    std::error_code error;
    return fs::canonical(device / "subsystem", error).filename().string();
}

}  // namespace

void parse_hardware_id(std::string_view hardware_id, PortInfo& info) {
    const std::string id = upper(hardware_id);
    if (id.rfind("USB", 0) != 0 && id.rfind("FTDIBUS", 0) != 0) return;
    const size_t vid = id.find("VID_");
    if (vid == std::string::npos) return;
    info.vid = parse_hex(std::string_view(id).substr(vid + 4, 4));
    const std::string_view after = std::string_view(id).substr(std::min(vid + 8, id.size()));
    if (after.size() >= 9 && after.substr(1, 4) == "PID_") info.pid = parse_hex(after.substr(5, 4));
}

std::vector<PortInfo> list_linux_ports(const fs::path& dev, const fs::path& sys) {
    constexpr std::array<std::string_view, 7> kPrefixes = {"ttyS", "ttyUSB", "ttyXRUSB", "ttyACM", "ttyAMA", "rfcomm", "ttyAP"};
    std::vector<std::pair<size_t, std::string>> names;  // in pyserial's order: by kind
    std::error_code error;
    for (fs::directory_iterator it(dev, error), end; !error && it != end; it.increment(error)) {
        const std::string name = it->path().filename().string();
        for (size_t kind = 0; kind < kPrefixes.size(); kind++)
            if (name.rfind(kPrefixes[kind], 0) == 0) names.emplace_back(kind, name);
    }
    std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) {
        return std::tuple(a.first, a.second.size(), a.second) < std::tuple(b.first, b.second.size(), b.second);
    });

    std::vector<PortInfo> ports;
    for (const auto& [kind, name] : names) {
        PortInfo info;
        info.device = (dev / name).string();
        info.description = "n/a";
        fs::path device = fs::canonical(sys / "class/tty" / name / "device", error);
        std::string subsystem = error ? "" : subsystem_of(device);
        // Kernels from 6.5 put two levels between a built-in port and its hardware
        while (subsystem == "serial-base") {
            device = device.parent_path();
            subsystem = subsystem_of(device);
        }
        if (subsystem == "platform") continue;  // a built-in port that isn't there
        if (subsystem == "usb" || subsystem == "usb-serial") {
            const fs::path interface = subsystem == "usb" ? device : device.parent_path();
            const fs::path usb = interface.parent_path();
            info.vid = parse_hex(read_line(usb / "idVendor").value_or(""));
            info.pid = parse_hex(read_line(usb / "idProduct").value_or(""));
            const auto product = read_line(usb / "product"), interface_name = read_line(interface / "interface");
            info.description = interface_name ? product.value_or("None") + " - " + *interface_name : product.value_or(name);
        } else if (subsystem == "pnp" || subsystem == "amba") {
            info.description = name;
        }
        ports.push_back(std::move(info));
    }
    return ports;
}

}  // namespace etvr::serial
