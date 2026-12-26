// The OpenXR layer and the SteamVR driver: what is written where, and what is left alone
#include <chrono>

#include <nlohmann/json.hpp>

#include "core/log.hpp"
#include "doctest.h"
#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "vr/openxr_layer_registration.hpp"
#include "vr/path_text.hpp"
#include "vr/steamvr_driver_registration.hpp"

using namespace etvr;
namespace fs = std::filesystem;
namespace layer = openxr_layer;
namespace driver = steamvr_driver;
using private_files::TempDir;
using Root = Registry::Root;

namespace {

void write(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    paths::atomic_write(file, text);
}

fs::path make_layer(const fs::path& dir) {
    write(dir / layer::library_name(), "x");
    write(dir / layer::kManifest,
          R"({"file_format_version":"1.0.0","api_layer":{"name":"é","library_path":"./x","list":[],"exts":[{"a":1}]}})");
    return dir;
}
std::string manifest_of(const fs::path& dir) { return path_text::native_text(dir / layer::kManifest); }

fs::path make_driver(const fs::path& root, const std::string& name = "eyetrackvr") {
    const fs::path dir = root / "steamvr_driver" / "eyetrackvr";
    write(dir / driver::binary_relpath(), "x");
    write(dir / driver::kManifest, "\xEF\xBB\xBF{\"alwaysActivate\":true,\"name\":\"" + name + "\"}");
    return dir;
}
std::string text_of(const fs::path& path) { return path_text::native_text(path); }

fs::path write_paths(const fs::path& dir, const std::vector<std::string>& drivers) {
    const fs::path file = dir / "openvrpaths.vrpath";
    write(file, nlohmann::ordered_json{{"version", 1}, {"runtime", {"C:\\SteamVR"}}, {"external_drivers", drivers}, {"config", {"C:\\cfg"}}}.dump());
    return file;
}
std::vector<std::string> drivers_in(const fs::path& file) {
    return nlohmann::json::parse(paths::read_file(file)).at("external_drivers").get<std::vector<std::string>>();
}

}  // namespace

TEST_CASE("the layer's registry value replaces other installs' and switched off ones, and is written once") {
    const TempDir tmp("etvr-layer-");
    const fs::path old = make_layer(tmp.path() / "old"), current = make_layer(tmp.path() / "new");
    MemoryRegistry registry;
    const layer::Target target{&registry, {}};
    const auto values = [&] { return registry.values(Root::CurrentUser, layer::kRegistryKey); };
    using Values = decltype(values());
    CHECK_FALSE(layer::is_installed(current, target));

    registry.set_dword(layer::kRegistryKey, manifest_of(old), 0);
    registry.set_dword(layer::kRegistryKey, "C:\\keep\\other.json", 1);
    CHECK(layer::installed_entries(target) == std::vector{manifest_of(old)});
    CHECK(layer::sync(true, current, target) == layer::Status::Installed);
    CHECK(values() == Values{{"C:\\keep\\other.json", int64_t{1}}, {manifest_of(current), int64_t{0}}});
    CHECK(layer::is_installed(current, target));
    CHECK(layer::sync(true, current, target) == layer::Status::AlreadyInstalled);

    registry.set_dword(layer::kRegistryKey, manifest_of(current), 1);
    CHECK_FALSE(layer::is_installed(current, target));
    CHECK(layer::installed_entries(target).empty());
    CHECK(layer::sync(true, current, target) == layer::Status::Installed);

    registry.set_dword(layer::kRegistryKey, "D:/old/" + std::string(layer::kManifest), 0);
    CHECK_FALSE(layer::is_installed(current, target));
    CHECK(layer::sync(false, std::nullopt, target) == layer::Status::Removed);
    CHECK(values() == Values{{"C:\\keep\\other.json", int64_t{1}}});
    CHECK(layer::sync(false, std::nullopt, target) == layer::Status::NotInstalled);
}

TEST_CASE("a layer entry that differs only in case or slashes is this one") {
    MemoryRegistry registry;
    const layer::Target target{&registry, {}};
    const fs::path dir = "C:/Program Files/EyeTrackVR/openxr_layer";
    const std::string entry = "c:\\PROGRAM files\\EyeTrackVR\\OpenXR_Layer\\xr_apilayer_eyetrackvr_EYE_GAZE.JSON";
    registry.set_dword(layer::kRegistryKey, entry, 0);
    CHECK(layer::is_installed(dir, target));
    CHECK(layer::sync(true, dir, target) == layer::Status::AlreadyInstalled);
    CHECK(registry.values(Root::CurrentUser, layer::kRegistryKey).size() == 1);
}

TEST_CASE("on Linux the layer's manifest names its library by absolute path, as the Python app writes it") {
    const TempDir tmp("etvr-layer-");
    const fs::path dir = make_layer(tmp.path() / "opt"), implicit = tmp.path() / "share" / "implicit.d";
    const layer::Target target{nullptr, implicit};
    CHECK(layer::sync(true, dir, target) == layer::Status::Installed);
    const std::string library = nlohmann::json(paths::to_utf8(dir / layer::library_name())).dump();
    CHECK(paths::read_file(implicit / layer::kManifest) ==
          "{\n    \"file_format_version\": \"1.0.0\",\n    \"api_layer\": {\n        \"name\": \"\\u00e9\",\n        \"library_path\": " +
              library + ",\n        \"list\": [],\n        \"exts\": [\n            {\n                \"a\": 1\n            }\n        ]\n    }\n}\n");
    CHECK(layer::is_installed(dir, target));
    CHECK(layer::sync(true, dir, target) == layer::Status::AlreadyInstalled);

    const fs::path moved = make_layer(tmp.path() / "moved");
    CHECK_FALSE(layer::is_installed(moved, target));
    CHECK(layer::sync(true, moved, target) == layer::Status::Installed);
    CHECK(layer::installed_entries(target) == std::vector{paths::to_utf8(implicit / layer::kManifest)});

    write(implicit / "other.json", "{}");
    CHECK(layer::sync(false, std::nullopt, target) == layer::Status::Removed);
    CHECK(layer::sync(false, std::nullopt, target) == layer::Status::NotInstalled);
    CHECK(fs::exists(implicit / "other.json"));
    CHECK_FALSE(layer::is_installed(tmp.path() / "none", target));
}

TEST_CASE("a layer or driver folder counts only when complete") {
    const TempDir tmp("etvr-bundle-");
    const fs::path layer_dir = tmp.path() / "openxr_layer";
    CHECK_FALSE(layer::bundled_layer_dir(layer_dir));
    make_layer(layer_dir);
    CHECK(layer::bundled_layer_dir(layer_dir) == layer_dir);
    fs::remove(layer_dir / layer::library_name());
    CHECK_FALSE(layer::bundled_layer_dir(layer_dir));
    MemoryRegistry registry;
    CHECK(layer::sync(true, std::nullopt, {&registry, {}}) == layer::Status::NoLayer);

    const fs::path driver_dir = make_driver(tmp.path());
    CHECK(driver::bundled_driver_dir(driver_dir) == driver_dir);
    fs::remove(driver_dir / driver::binary_relpath());
    CHECK_FALSE(driver::bundled_driver_dir(driver_dir));
    // The build folders the native parts' README tells to use
    CHECK(layer::expected_layer_dir() == paths::source_root() / "build/openxr_layer/eyetrackvr_openxr_layer");
    CHECK(driver::expected_driver_dir() == paths::source_root() / "build/steamvr_driver/eyetrackvr");
}

TEST_CASE("the driver is listed once, in place of other installs' and removed ones") {
    const TempDir tmp("etvr-driver-");
    const fs::path ours = make_driver(tmp.path() / "new"), old = make_driver(tmp.path() / "old");
    const fs::path lookalike = make_driver(tmp.path() / "vendor", "somethingelse");
    const std::string gone = text_of(tmp.path() / "removed" / "steamvr_driver" / "eyetrackvr") + "/";
    const std::string unrelated_gone = text_of(tmp.path() / "x" / "somedriver");
    const fs::path file = write_paths(tmp.path(), {text_of(old), "C:\\keep", gone, unrelated_gone, text_of(lookalike)});
    CHECK(driver::registered_entries(file) == std::vector{text_of(old), gone});

    CHECK(driver::sync(true, file, ours) == driver::Status::Registered);
    CHECK(drivers_in(file) == std::vector<std::string>{"C:\\keep", unrelated_gone, text_of(lookalike), text_of(ours)});

    fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::hours(1));
    const auto written = fs::last_write_time(file);
    CHECK(driver::sync(true, file, ours) == driver::Status::AlreadyRegistered);
    CHECK(fs::last_write_time(file) == written);

    CHECK(driver::sync(false, file, std::nullopt) == driver::Status::Unregistered);
    CHECK(drivers_in(file) == std::vector<std::string>{"C:\\keep", unrelated_gone, text_of(lookalike)});
    CHECK(driver::sync(false, file, std::nullopt) == driver::Status::NotRegistered);
}

TEST_CASE("SteamVR's file keeps everything else, in Python's layout") {
    const TempDir tmp("etvr-driver-");
    const fs::path file = tmp.path() / "openvrpaths.vrpath", ours = make_driver(tmp.path());
    write(file, "\xEF\xBB\xBF{\"version\":1,\"external_drivers\":null,\"config\":[],\"n\":null,\"o\":{},\"name\":\"é\"}");
    CHECK(driver::sync(true, file, ours) == driver::Status::Registered);
    CHECK(paths::read_file(file) == "{\n\t\"version\": 1,\n\t\"external_drivers\": [\n\t\t" + nlohmann::json(text_of(ours)).dump() +
                                        "\n\t],\n\t\"config\": [],\n\t\"n\": null,\n\t\"o\": {},\n\t\"name\": \"\\u00e9\"\n}\n");

    write(file, "{ not json");
    CHECK(driver::sync(true, file, ours) == driver::Status::NotRegistered);
    CHECK(paths::read_file(file) == "{ not json");
    CHECK_FALSE(driver::registered_entries(file));
    CHECK(driver::sync(true, std::nullopt, ours) == driver::Status::NoSteamVr);
    CHECK(driver::sync(true, file, std::nullopt) == driver::Status::NoDriver);
}

TEST_CASE("the files are looked for in this user's folders") {
    const TempDir tmp("etvr-home-");
    const auto set = [](const char* name, const fs::path& value) { os::set_env(name, paths::to_utf8(value)); };
    set("LOCALAPPDATA", tmp.path());
    set("HOME", tmp.path());
    set("XDG_CONFIG_HOME", {});
    CHECK_FALSE(driver::openvrpaths_file());
    if (os::kIsWindows) {
        write(tmp.path() / "openvr/openvrpaths.vrpath", "{}");
        CHECK(driver::openvrpaths_file() == tmp.path() / "openvr" / "openvrpaths.vrpath");
        return;
    }
    const fs::path flatpak = tmp.path() / ".var/app/com.valvesoftware.Steam/.config/openvr/openvrpaths.vrpath";
    write(flatpak, "{}");
    CHECK(driver::openvrpaths_file() == flatpak);
    write(tmp.path() / "xdg/openvr/openvrpaths.vrpath", "{}");
    set("XDG_CONFIG_HOME", tmp.path() / "xdg");
    CHECK(driver::openvrpaths_file() == tmp.path() / "xdg/openvr/openvrpaths.vrpath");

    set("XDG_DATA_HOME", {});
    CHECK(layer::default_target().implicit_dir == tmp.path() / ".local/share/openxr/1/api_layers/implicit.d");
    set("XDG_DATA_HOME", tmp.path() / "data");
    CHECK(layer::default_target().implicit_dir == tmp.path() / "data/openxr/1/api_layers/implicit.d");
}
