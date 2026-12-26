#include "core/paths.hpp"
#include "doctest.h"
#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "platform/registry.hpp"
#include "platform/shell.hpp"

using namespace etvr;

TEST_CASE("a Steam Frame is known by its eye-camera socket") {
    const std::string head = "Num       RefCount Protocol Flags    Type St Inode Path\n";
    CHECK(os::lists_dsp_service(head + "0000: 00000002 00000000 00010000 0001 01 9 @dsp_service\n"));
    CHECK(os::lists_dsp_service(head + "0000: 00000002 00000000 00010000 0001 01 9 @dsp_service  \r\nx: /tmp/other"));
    CHECK_FALSE(os::lists_dsp_service(head + "0000: 00000002 00000000 00010000 0001 01 9 @dsp_service_other\n"));
    CHECK_FALSE(os::lists_dsp_service(""));
}

TEST_CASE("the OS is described as in Python's bug reports") {
    const std::string text = os::description();
    CAPTURE(text);
    if (os::kIsWindows) CHECK((text.starts_with("Windows-1") || text.starts_with("Windows-20")));  // 11, 2022Server
    if (os::kIsMac) CHECK(text.starts_with("macOS-"));
    if (os::kIsMac) CHECK(text.find("-64bit-Mach-O") != std::string::npos);
    if (os::kIsLinux) CHECK(text.find("-" + os::machine() + "-with-glibc2.") != std::string::npos);
    CHECK(os::is_arm64() == (os::machine() == "arm64" || os::machine() == "aarch64" || os::machine() == "ARM64"));
}

TEST_CASE("environment values are UTF-8 and can be kept") {
    os::set_env("ETVR_TEST_ENV", "gr\xC3\xBC\xC3\x9F");
    os::set_env("ETVR_TEST_ENV", "other", false);
    CHECK(paths::env("ETVR_TEST_ENV") == "gr\xC3\xBC\xC3\x9F");
}

TEST_CASE("only web addresses are handed to the browser") {
    // None of these may start anything
    for (const char* url : {"", "https://", "file:///etc/passwd", "javascript:alert(1)", "/bin/ls", "https://a b", "https://a\n", "https://a\" -x",
                            "ftp://example.com", " https://example.com"}) {
        CHECK_FALSE(shell::open_url(url));
    }
}

TEST_CASE("installers and elevated commands exist on Windows only") {
    if (os::kIsWindows) return;
    CHECK_FALSE(shell::run_elevated("/c exit"));
    CHECK_THROWS_AS(shell::open_file("setup.exe"), std::system_error);
}

TEST_CASE("a build from the repository finds the overlay beside it") {
    REQUIRE_FALSE(paths::source_root().empty());
    CHECK(paths::fs::exists(paths::source_root() / "version.txt"));
    const std::string expected = os::kIsWindows ? "windows" : os::is_arm64() ? "linux-arm64" : "linux";
    CHECK(paths::overlay_dir() == paths::source_root() / "overlay" / expected);
}

TEST_CASE("the registry reads back what it was given, and is empty elsewhere") {
    Registry& registry = system_registry();
    const std::string key = "Software\\EyeTrackVR-Test";
    if (!os::kIsWindows) {
        CHECK_FALSE(registry.get(Registry::Root::CurrentUser, key, "x"));
        CHECK(registry.values(Registry::Root::LocalMachine, key).empty());
        CHECK_THROWS_AS(registry.set_dword(key, "x", 1), std::system_error);
        return;
    }
    const std::string longer(3000, 'x');
    registry.set_dword(key, "number", 0xFFFFFFFF);
    registry.set_string(key, "gr\xC3\xBC\xC3\x9F", longer);
    CHECK(registry.get_int(Registry::Root::CurrentUser, key, "number") == 0xFFFFFFFFll);
    CHECK(registry.get_string(Registry::Root::CurrentUser, key, "gr\xC3\xBC\xC3\x9F") == longer);
    CHECK(registry.values(Registry::Root::CurrentUser, key).size() == 2);
    registry.remove(key, "number");
    registry.remove(key, "gr\xC3\xBC\xC3\x9F");
    registry.remove(key, "missing");
    CHECK(registry.values(Registry::Root::CurrentUser, key).empty());
}
