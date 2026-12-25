#include <fmt/format.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <cstdlib>
#ifdef __APPLE__
#include <sys/sysctl.h>
#elif defined(__GLIBC__)
#include <gnu/libc-version.h>
#endif

#include "platform/os.hpp"

namespace etvr::os {

std::string machine() {
    utsname names{};
    uname(&names);
    return names.machine;
}

std::string description() {
    utsname names{};
    uname(&names);
#ifdef __APPLE__
    char version[64] = {};
    size_t size = sizeof(version) - 1;
    sysctlbyname("kern.osproductversion", version, &size, nullptr, 0);
    return fmt::format("macOS-{}-{}-{}-64bit-Mach-O", version, names.machine, is_arm64() ? "arm" : "i386");
#else
#ifdef __GLIBC__
    const std::string library = fmt::format("glibc{}", gnu_get_libc_version());
#else
    const std::string library;
#endif
    return fmt::format("{}-{}-{}-with-{}", names.sysname, names.release, names.machine, library);
#endif
}

unsigned user_id() { return getuid(); }

void set_env(const char* name, const std::string& value, bool overwrite) { setenv(name, value.c_str(), overwrite ? 1 : 0); }

void set_timer_resolution(bool) {}

}  // namespace etvr::os
