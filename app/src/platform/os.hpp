// Facts about this computer and small process-wide switches
#pragma once
#include <string>
#include <string_view>

namespace etvr::os {

#if defined(_WIN32)
inline constexpr bool kIsWindows = true, kIsMac = false, kIsLinux = false;
#elif defined(__APPLE__)
inline constexpr bool kIsWindows = false, kIsMac = true, kIsLinux = false;
#else
inline constexpr bool kIsWindows = false, kIsMac = false, kIsLinux = true;
#endif

// Python's sys.platform, for texts and logs: "win32", "darwin" or "linux"
std::string_view platform_name();
// Python's platform.machine(): "AMD64" / "ARM64" on Windows, "x86_64" / "aarch64" on Linux, "arm64" on macOS
std::string machine();
bool is_arm64();
// Like Python's platform.platform(), for bug reports: "Windows-11-10.0.26100-SP0". Holds no user or host name
std::string description();
// getuid(); 0 on Windows
unsigned user_id();

// True on a Steam Frame with its eye-camera service up (frame_eye.is_steam_frame). Checked once, then cached. Any thread
bool is_steam_frame();
// The check behind it: whether the text of /proc/net/unix lists the socket "@dsp_service"
bool lists_dsp_service(std::string_view proc_net_unix);

// UTF-8. Only from main() before other threads start. With overwrite false an existing value stays
void set_env(const char* name, const std::string& value, bool overwrite = true);

// 1 ms system timer on Windows while on (timeBeginPeriod); nothing elsewhere. Any thread; repeated calls with the same value
// do nothing. A failure is logged
void set_timer_resolution(bool high);

// macOS: gives back freed memory that the allocator still holds, over 100 MB after the start, in about a millisecond. Nothing
// elsewhere. Any thread
void trim_heap();

}  // namespace etvr::os
