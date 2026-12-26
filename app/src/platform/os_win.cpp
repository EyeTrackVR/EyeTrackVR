#include "platform/win_util.hpp"

#include <fmt/format.h>
#include <mmsystem.h>

#include <mutex>

#include "core/log.hpp"
#include "platform/os.hpp"

namespace etvr::os {
namespace {

const log::Logger logger("eyetrackapp");

// The real version; GetVersionEx tells programs an older one
OSVERSIONINFOEXW windows_version() {
    OSVERSIONINFOEXW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    using RtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOEXW*);
    if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (const FARPROC found = GetProcAddress(ntdll, "RtlGetVersion")) {
            reinterpret_cast<RtlGetVersion>(reinterpret_cast<void*>(found))(&info);
        }
    }
    return info;
}

const char* release(const OSVERSIONINFOEXW& info) {
    if (info.wProductType == VER_NT_WORKSTATION) return info.dwBuildNumber >= 22000 ? "11" : "10";
    if (info.dwBuildNumber >= 26100) return "2025Server";
    if (info.dwBuildNumber >= 20348) return "2022Server";
    return info.dwBuildNumber >= 17763 ? "2019Server" : "2016Server";
}

// Windows 11 gives a covered or minimized window, the normal state in VR, the slow timer again unless the process objects.
// Older versions may refuse the flag, and need none
void keep_timer_resolution(bool on) {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = on ? PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION : 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

}  // namespace

std::string machine() {
    USHORT process = 0, native = 0;
    if (!IsWow64Process2(GetCurrentProcess(), &process, &native)) native = IMAGE_FILE_MACHINE_AMD64;
    return native == IMAGE_FILE_MACHINE_ARM64 ? "ARM64" : "AMD64";
}

std::string description() {
    const OSVERSIONINFOEXW info = windows_version();
    return fmt::format("Windows-{}-{}.{}.{}-SP{}", release(info), info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber,
                       info.wServicePackMajor);
}

unsigned user_id() { return 0; }

void set_env(const char* name, const std::string& value, bool overwrite) {
    const std::wstring wide_name = win::wide(name);
    if (!overwrite && _wgetenv(wide_name.c_str())) return;
    _wputenv_s(wide_name.c_str(), win::wide(value).c_str());
}

void set_timer_resolution(bool high) {
    static std::mutex mutex;
    static bool on = false;
    std::lock_guard lock(mutex);
    if (on == high) return;
    if (!high) {
        timeEndPeriod(1);
    } else if (const MMRESULT result = timeBeginPeriod(1); result != TIMERR_NOERROR) {
        logger.warning("Failed to set timer resolution: {}", result);
        return;
    }
    keep_timer_resolution(high);
    on = high;
}

}  // namespace etvr::os
