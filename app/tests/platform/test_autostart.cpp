#include <fstream>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/login_autostart.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/process.hpp"

using namespace etvr;
namespace la = login_autostart;

TEST_CASE("the autostart entry quotes its command as the XDG spec asks") {
    if (os::kIsWindows) return;  // the folder in Path is a Linux one
    // Exec line from the Python app's desktop_entry()
    CHECK(la::desktop_entry({"/opt/Eye Track/100%/$x`\"\\/EyeTrackApp", "--background"}) ==
          "[Desktop Entry]\n"
          "Type=Application\n"
          "Name=EyeTrackVR\n"
          "Comment=Start EyeTrackVR in the background; it tracks while a VR game runs\n"
          "Exec=\"/opt/Eye Track/100%%/\\$x\\`\\\"\\\\/EyeTrackApp\" --background\n"
          "Path=/opt/Eye Track/100%/$x`\"\\\n"
          "Terminal=false\n"
          "X-GNOME-Autostart-enabled=true\n");
}

TEST_CASE("the Windows value is added, corrected and removed, and written only when it differs") {
    struct Counting : Registry {
        MemoryRegistry store;
        int writes = 0;
        std::optional<RegistryValue> get(Root root, const std::string& key, const std::string& name) const override {
            return store.get(root, key, name);
        }
        std::vector<std::pair<std::string, RegistryValue>> values(Root root, const std::string& key) const override {
            return store.values(root, key);
        }
        void set_dword(const std::string&, const std::string&, uint32_t) override { FAIL("not a number"); }
        void set_string(const std::string& key, const std::string& name, const std::string& value) override {
            ++writes;
            store.set_string(key, name, value);
        }
        void remove(const std::string& key, const std::string& name) override {
            ++writes;
            store.remove(key, name);
        }
    } registry;
    const auto value = [&] { return registry.get_string(Registry::Root::CurrentUser, la::kRunKey, la::kValueName); };
    la::sync_run_value(registry, false, "x");
    CHECK(registry.writes == 0);
    la::sync_run_value(registry, true, "old.exe --background");
    la::sync_run_value(registry, true, "new.exe --background");
    la::sync_run_value(registry, true, "new.exe --background");
    CHECK(value() == "new.exe --background");
    CHECK(registry.writes == 2);
    la::sync_run_value(registry, false, "x");
    CHECK_FALSE(value());
}

TEST_CASE("the autostart file is added, corrected and removed") {
    const private_files::TempDir dir("etvr-autostart-");
    const auto file = dir.path() / "autostart" / la::kDesktopName;
    la::sync_desktop(file, false, "");  // nothing there: fine
    la::sync_desktop(file, true, "one");
    la::sync_desktop(file, true, "two");
    CHECK(paths::read_file(file) == "two");
    const auto old = paths::fs::file_time_type::clock::now() - std::chrono::hours(1);
    paths::fs::last_write_time(file, old);
    const auto stamp = paths::fs::last_write_time(file);
    la::sync_desktop(file, true, "two");
    CHECK(paths::fs::last_write_time(file) == stamp);  // the same text isn't written again
    la::sync_desktop(file, false, "");
    CHECK_FALSE(paths::fs::exists(file));
}

TEST_CASE("sign-in start can be switched on and off on Linux, and not at all on macOS") {
    if (os::kIsWindows) return;  // would change the user's registry
    const private_files::TempDir dir("etvr-autostart-");
    const std::string before = paths::env("XDG_CONFIG_HOME");
    os::set_env("XDG_CONFIG_HOME", dir.path().string());
    CHECK(la::set_enabled(true) == os::kIsLinux);
    CHECK(la::is_enabled() == os::kIsLinux);
    if (os::kIsLinux) {
        const std::string entry = paths::read_file(dir.path() / "autostart" / "eyetrackvr-background.desktop");
        CHECK(entry.find(process::self_command()[0]) != std::string::npos);
        CHECK(entry.find(" --background\n") != std::string::npos);
        CHECK(la::set_enabled(false));
        CHECK_FALSE(la::is_enabled());
        paths::atomic_write(dir.path() / "file", "x");
        os::set_env("XDG_CONFIG_HOME", (dir.path() / "file").string());
        CHECK_FALSE(la::set_enabled(true));  // can't be written: told, not thrown
    }
    os::set_env("XDG_CONFIG_HOME", before);
}
