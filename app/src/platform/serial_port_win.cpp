#include "platform/win_util.hpp"

#include <devguid.h>
#include <setupapi.h>

#include <algorithm>
#include <iterator>

#include "platform/serial_port.hpp"

namespace etvr::serial {

namespace {

[[noreturn]] void fail(const std::string& what) { throw std::system_error(win::last_error(), what); }

std::string device_text(HDEVINFO devices, SP_DEVINFO_DATA& device, DWORD property) {
    wchar_t text[256] = {};
    // Leaves room for the terminator, which the registry doesn't promise
    if (!SetupDiGetDeviceRegistryPropertyW(devices, &device, property, nullptr, reinterpret_cast<BYTE*>(text),
                                           sizeof text - sizeof(wchar_t), nullptr))
        return {};
    return win::utf8(text);
}

std::string port_name(HDEVINFO devices, SP_DEVINFO_DATA& device) {
    const HKEY key = SetupDiOpenDevRegKey(devices, &device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (key == INVALID_HANDLE_VALUE) return {};
    wchar_t name[256] = {};
    DWORD bytes = sizeof name;
    const LSTATUS status = RegGetValueW(key, nullptr, L"PortName", RRF_RT_REG_SZ, nullptr, name, &bytes);
    RegCloseKey(key);
    return status == ERROR_SUCCESS ? win::utf8(name) : std::string();
}

class WindowsPort final : public Port {
public:
    WindowsPort(const std::string& device, const PortOptions& options) : device_(device) {
        const std::string path = device.rfind("\\\\", 0) == 0 ? device : "\\\\.\\" + device;  // COM10 and up need the prefix
        handle_ = win::own(CreateFileW(win::wide(path).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!handle_) fail("could not open " + device);
        if (options.buffer_bytes > 0) {
            const auto size = static_cast<DWORD>(options.buffer_bytes);
            SetupComm(handle_.get(), size, size);  // a wish: drivers may refuse it
        }
        COMMTIMEOUTS timeouts{};
        if (options.read_timeout_s > 0)
            timeouts.ReadTotalTimeoutConstant = std::max<DWORD>(static_cast<DWORD>(options.read_timeout_s * 1000), 1);
        else
            timeouts.ReadIntervalTimeout = MAXDWORD;
        if (!SetCommTimeouts(handle_.get(), &timeouts)) fail("could not configure " + device);
        DCB settings{};
        settings.DCBlength = sizeof settings;
        if (!GetCommState(handle_.get(), &settings)) fail("could not configure " + device);
        settings.BaudRate = static_cast<DWORD>(options.baud);
        settings.ByteSize = 8;
        settings.Parity = NOPARITY;
        settings.StopBits = ONESTOPBIT;
        settings.fBinary = TRUE;
        settings.fParity = FALSE;
        settings.fRtsControl = RTS_CONTROL_ENABLE;
        settings.fDtrControl = DTR_CONTROL_ENABLE;
        settings.fOutxCtsFlow = settings.fOutxDsrFlow = settings.fDsrSensitivity = FALSE;
        settings.fOutX = settings.fInX = FALSE;
        settings.fNull = settings.fErrorChar = settings.fAbortOnError = FALSE;
        if (!SetCommState(handle_.get(), &settings)) fail("could not configure " + device);
    }

    const std::string& device() const override { return device_; }

    size_t available() override {
        DWORD errors = 0;
        COMSTAT state{};
        // Also clears an overrun, after which reading would stop
        if (!ClearCommError(handle_.get(), &errors, &state)) fail(device_ + " was disconnected");
        return state.cbInQue;
    }

    size_t read(void* out, size_t size) override {
        DWORD count = 0;
        const auto wanted = static_cast<DWORD>(std::min<size_t>(size, MAXDWORD));
        if (!ReadFile(handle_.get(), out, wanted, &count, nullptr)) fail("could not read from " + device_);
        return count;
    }

    void discard_input() override {
        if (!PurgeComm(handle_.get(), PURGE_RXCLEAR | PURGE_RXABORT)) fail("could not clear the input of " + device_);
    }

private:
    const std::string device_;
    win::Handle handle_;
};

}  // namespace

std::vector<PortInfo> list_ports() {
    std::vector<PortInfo> ports;
    for (const wchar_t* kind : {L"Ports", L"Modem"}) {
        GUID classes[8];
        DWORD class_count = 0;
        if (!SetupDiClassGuidsFromNameW(kind, classes, static_cast<DWORD>(std::size(classes)), &class_count)) continue;
        for (DWORD c = 0; c < std::min<DWORD>(class_count, static_cast<DWORD>(std::size(classes))); c++) {
            const HDEVINFO devices = SetupDiGetClassDevsW(&classes[c], nullptr, nullptr, DIGCF_PRESENT);
            if (devices == INVALID_HANDLE_VALUE) continue;
            SP_DEVINFO_DATA device{};
            device.cbSize = sizeof device;
            for (DWORD i = 0; SetupDiEnumDeviceInfo(devices, i, &device); i++) {
                PortInfo info;
                info.device = port_name(devices, device);
                if (info.device.empty() || info.device.rfind("LPT", 0) == 0) continue;  // printer ports share the class
                wchar_t id[256] = {};
                if (SetupDiGetDeviceInstanceIdW(devices, &device, id, static_cast<DWORD>(std::size(id)), nullptr))
                    parse_hardware_id(win::utf8(id), info);
                else
                    parse_hardware_id(device_text(devices, device, SPDRP_HARDWAREID), info);
                info.description = device_text(devices, device, SPDRP_FRIENDLYNAME);
                if (info.description.empty()) info.description = "n/a";
                ports.push_back(std::move(info));
            }
            SetupDiDestroyDeviceInfoList(devices);
        }
    }
    return ports;
}

std::unique_ptr<Port> open_port(const std::string& device, const PortOptions& options) {
    return std::make_unique<WindowsPort>(device, options);
}

}  // namespace etvr::serial
