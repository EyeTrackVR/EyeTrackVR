// "Start and Stop With SteamVR" against a stand-in SteamVR
#include <algorithm>
#include <atomic>
#include <deque>

#include <nlohmann/json.hpp>

#include "core/ui_thread.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "vr/openvr_loader.hpp"
#include "vr/openvr_service.hpp"

using namespace etvr;
namespace fs = std::filesystem;
using private_files::TempDir;

namespace {

// What SteamVR knows and was told. calls is guarded by the service, which uses one thread at a time
struct SteamVr {
    std::atomic<int> tries{0}, opened{0}, closed{0};
    std::atomic<bool> server{true};
    ::vr::EVRInitError refuse = ::vr::VRInitError_None;
    std::string refuse_name;
    bool installed = false;
    std::string binary, arguments;  // of the registration
    std::deque<::vr::EVRApplicationError> add_errors;
    std::deque<uint32_t> events;
    bool lost = false;  // the connection broke
    std::vector<std::string> calls;
};

class Session final : public OpenVrSession {
public:
    explicit Session(SteamVr& steam) : steam_(steam) { ++steam_.opened; }
    ~Session() override { ++steam_.closed; }

    bool poll_event(OpenVrEvent& event) override {
        if (steam_.lost) throw OpenVrError("lost");
        if (steam_.events.empty()) return false;
        event.type = steam_.events.front();
        steam_.events.pop_front();
        return true;
    }
    void acknowledge_quit() override { steam_.calls.push_back("acknowledge"); }
    std::array<float, 4> projection_raw(::vr::EVREye) override { return {}; }
    bool hmd_connected() override { return true; }
    std::string hmd_string(::vr::ETrackedDeviceProperty) override { return ""; }
    std::pair<bool, ::vr::ETrackedPropertyError> hmd_bool(::vr::ETrackedDeviceProperty) override { return {}; }
    std::string property_error_name(::vr::ETrackedPropertyError) override { return ""; }
    std::string runtime_version() override { return ""; }
    void identify_application(int pid, const std::string& key) override {
        CHECK(pid == process::current_pid());
        CHECK(key == kOpenVrAppKey);
    }
    bool is_application_installed(const std::string&) override { return steam_.installed; }
    std::string application_string(const std::string&, ::vr::EVRApplicationProperty property) override {
        return property == ::vr::VRApplicationProperty_BinaryPath_String ? steam_.binary : steam_.arguments;
    }
    void add_application_manifest(const fs::path& manifest) override {
        CHECK(fs::exists(manifest));
        steam_.calls.push_back("add " + paths::to_utf8(manifest));
        if (steam_.add_errors.empty()) return;
        const auto error = steam_.add_errors.front();
        steam_.add_errors.pop_front();
        if (error != ::vr::VRApplicationError_None) throw OpenVrApplicationError(error, "ApplicationError_Fake");
    }
    void remove_application_manifest(const fs::path& manifest) override { steam_.calls.push_back("remove " + paths::to_utf8(manifest)); }
    void set_application_auto_launch(const std::string&, bool on) override { steam_.calls.push_back(on ? "auto on" : "auto off"); }
    int scene_process_id() override { return 0; }
    std::string application_key_of(int) override { return ""; }
    OpenVrOverlays& overlays() override { throw OpenVrError("none"); }

private:
    SteamVr& steam_;
};

struct World {
    TempDir tmp{"etvr-openvr-"};
    fs::path root = fs::canonical(tmp.path());
    fs::path install = root / "install", config = root / "config";
    SteamVr steam;
    std::atomic<double> now{100.0};
    std::unique_ptr<OpenVrService> service;

    World() {
        fs::create_directories(install);
        fs::create_directories(config);
        OpenVrServiceDeps deps;
        deps.open = [this]() -> std::unique_ptr<OpenVrSession> {
            const auto error = steam.refuse;
            const std::string name = steam.refuse_name;
            ++steam.tries;
            if (error != ::vr::VRInitError_None) throw OpenVrInitError(error, name);
            return std::make_unique<Session>(steam);
        };
        deps.server_running = [this] { return steam.server.load(); };
        deps.clock = [this] { return now.load(); };
        deps.binary = install / "EyeTrackApp";
        deps.app_dir = install;
        deps.manifest_dir = config;
        service = std::make_unique<OpenVrService>(deps);
    }
    void refuse(::vr::EVRInitError error, const std::string& name = "") {
        steam.refuse = error;
        steam.refuse_name = name;
    }
    std::string manifest() const { return paths::to_utf8(config / kOpenVrManifestName); }
    std::string old_manifest() const { return paths::to_utf8(install / kOpenVrManifestName); }
    // Polls until the background connection is up
    bool connect() {
        for (const double end = now_s() + 5; !service->connected() && now_s() < end; sleep_s(0.002)) CHECK_FALSE(service->poll_quit_event());
        return service->connected();
    }
};
using Calls = std::vector<std::string>;

}  // namespace

TEST_CASE("the manifest SteamVR starts the app from") {
    const char* key = os::kIsWindows ? "binary_path_windows" : os::kIsMac ? "binary_path_osx" : "binary_path_linux";
    CHECK(openvr_manifest("app", "dir").dump() ==
          "{\"source\":\"builtin\",\"applications\":[{\"app_key\":\"etvr.etvrapp\",\"launch_type\":\"binary\",\"is_dashboard_overlay\":true,"
          "\"working_directory\":\"dir\",\"strings\":{\"en_us\":{\"name\":\"EyeTrackVR\",\"description\":"
          "\"EyeTrackVR translates a camera feed into eye/face tracking data.\"}},\"" +
              std::string(key) + "\":\"app\"}]}");
}

TEST_CASE("turning the option on registers and always enables auto-launch, off takes it all back") {
    World w;
    w.steam.installed = true;  // even when SteamVR knows the app already
    w.steam.binary = paths::to_utf8(w.install / "x" / ".." / "EyeTrackApp");
    w.service->set_autostart(true);
    CHECK(w.steam.calls == Calls{"add " + w.manifest(), "auto on"});  // the same install is not removed first
    CHECK(w.service->autostart());
    CHECK(w.service->registered());
    CHECK(fs::exists(w.config / kOpenVrManifestName));

    paths::atomic_write(w.install / kOpenVrManifestName, "{}");  // from an older version
    w.steam.calls.clear();
    w.service->set_autostart(false);
    CHECK(w.steam.calls == Calls{"auto off", "remove " + w.manifest(), "remove " + w.old_manifest()});
    CHECK_FALSE(fs::exists(w.config / kOpenVrManifestName));
    CHECK_FALSE(fs::exists(w.install / kOpenVrManifestName));
    CHECK_FALSE(w.service->connected());
    CHECK(w.steam.opened == w.steam.closed);
}

TEST_CASE("app start keeps auto-launch as the user set it in SteamVR, but turns it on the first time") {
    World w;
    w.service->start(false);
    CHECK(w.steam.opened == 0);
    SUBCASE("known to SteamVR") {
        w.steam.installed = true;
        w.service->start(true);
        CHECK(w.steam.calls == Calls{"add " + w.manifest()});
    }
    SUBCASE("first registration") {
        w.service->start(true);
        CHECK(w.steam.calls == Calls{"add " + w.manifest(), "auto on"});
    }
    CHECK(w.service->registered());
}

TEST_CASE("a registration of another install is replaced") {
    World w;
    w.steam.installed = true;
    const fs::path old = w.root / "old one";
    SUBCASE("its program") { w.steam.binary = paths::to_utf8(old / "eyetrackapp.exe"); }
    SUBCASE("a script run by Python") {
        w.steam.binary = paths::to_utf8(w.install / "EyeTrackApp");
        w.steam.arguments = "\"" + paths::to_utf8(old / "eyetrackapp.py") + "\"";
    }
    w.service->start(true);
    const Calls calls = w.steam.calls;
    CHECK(std::count(calls.begin(), calls.end(), "remove " + paths::to_utf8(old / kOpenVrManifestName)) == 1);
    CHECK(calls.back() == "add " + w.manifest());
}

TEST_CASE("the manifest older versions left next to the app is unregistered and deleted") {
    World w;
    paths::atomic_write(w.install / kOpenVrManifestName, "{}");
    w.steam.installed = true;
    w.steam.binary = paths::to_utf8(w.install / "EyeTrackApp");
    w.service->start(true);
    CHECK(w.steam.calls == Calls{"remove " + w.old_manifest(), "add " + w.manifest()});
    CHECK_FALSE(fs::exists(w.install / kOpenVrManifestName));
}

TEST_CASE("an app key somebody else holds is taken over") {
    World w;
    w.steam.add_errors = {::vr::VRApplicationError_AppKeyAlreadyExists};
    w.service->set_autostart(true);
    CHECK(w.steam.calls == Calls{"add " + w.manifest(), "remove " + w.manifest(), "add " + w.manifest(), "auto on"});
    CHECK(w.service->registered());
}

TEST_CASE("a failure tells the user why and turns the option off") {
    World w;
    std::string reason;
    w.service->set_on_failed([&](const std::string& why) { reason = why; });
    SUBCASE("registration") {
        w.steam.add_errors = {::vr::VRApplicationError_InvalidManifest};
        w.service->on_config_update({{"gui_openvr_autostart", true}});
        ui_thread::drain();
        CHECK(reason == "Register manifest failed: ApplicationError_Fake");
    }
    SUBCASE("no headset") {
        w.refuse(::vr::VRInitError_Init_HmdNotFound);
        w.service->on_config_update({{"gui_openvr_autostart", true}});
        ui_thread::drain();
        CHECK(reason == "No headset connected");
    }
    SUBCASE("something else") {
        w.refuse(::vr::VRInitError_Init_Internal, "InitError_Init_Internal");
        w.service->on_config_update({{"gui_openvr_autostart", true}});
        ui_thread::drain();
        CHECK(reason == "Unknown SteamVR initialization error (InitError_Init_Internal)");
    }
    SUBCASE("a folder that can't be written") {
        fs::remove(w.config);
        paths::atomic_write(w.config, "a file");
        w.service->on_config_update({{"gui_openvr_autostart", true}});
        ui_thread::drain();
        CHECK_FALSE(reason.empty());
    }
    CHECK_FALSE(w.service->autostart());
    CHECK_FALSE(w.service->connected());
    CHECK(w.steam.opened == w.steam.closed);  // left open, it would never answer SteamVR's quit
    CHECK_FALSE(w.service->poll_quit_event());
}

TEST_CASE("app start survives a folder that can't be written") {
    World w;
    fs::remove(w.config);
    paths::atomic_write(w.config, "a file");
    w.service->start(true);
    CHECK(w.service->autostart());
    CHECK_FALSE(w.service->registered());
}

TEST_CASE("turned on while SteamVR is closed, it is applied when SteamVR starts") {
    World w;
    w.refuse(::vr::VRInitError_Init_NoServerForBackgroundApp);
    w.steam.installed = true;
    w.service->set_autostart(true);
    CHECK(w.service->autostart());
    CHECK(fs::exists(w.config / kOpenVrManifestName));  // SteamVR may find it by itself
    w.refuse(::vr::VRInitError_None);
    CHECK(w.connect());
    CHECK(w.service->registered());
    CHECK(w.steam.calls == Calls{"add " + w.manifest(), "auto on"});
}

TEST_CASE("SteamVR started later connects in the background, tried every few seconds") {
    World w;
    w.refuse(::vr::VRInitError_Init_NoServerForBackgroundApp);
    w.steam.installed = true;
    w.service->start(true);
    for (const double end = now_s() + 5; w.steam.tries < 2 && now_s() < end; sleep_s(0.002)) w.service->poll_quit_event();
    REQUIRE(w.steam.tries == 2);  // at the start, and the first one in the background
    w.refuse(::vr::VRInitError_None);
    for (int i = 0; i < 20; ++i, sleep_s(0.002)) w.service->poll_quit_event();
    CHECK_FALSE(w.service->connected());
    w.now = w.now + kSteamVrReconnectS;
    CHECK(w.connect());
    CHECK(w.steam.calls == Calls{"add " + w.manifest()});  // auto-launch stays as set in SteamVR
}

TEST_CASE("SteamVR's quit is answered and reported once") {
    World w;
    w.service->start(true);
    w.steam.calls.clear();
    CHECK_FALSE(w.service->poll_quit_event());
    w.steam.events = {::vr::VREvent_DashboardActivated, ::vr::VREvent_Quit, ::vr::VREvent_Quit};
    CHECK(w.service->poll_quit_event());
    CHECK(w.steam.calls == Calls{"acknowledge"});
    CHECK_FALSE(w.service->connected());
    CHECK(w.steam.closed == 1);
}

TEST_CASE("a SteamVR that crashed is let go of and waited for") {
    World w;
    w.service->start(true);
    SUBCASE("its process is gone") {
        w.steam.server = false;
        for (const double end = now_s() + 5; w.service->connected() && now_s() < end; sleep_s(0.002)) CHECK_FALSE(w.service->poll_quit_event());
        w.steam.server = true;
    }
    SUBCASE("a call failed") {
        w.steam.lost = true;
        CHECK_FALSE(w.service->poll_quit_event());
        w.steam.lost = false;
    }
    CHECK_FALSE(w.service->connected());
    CHECK_FALSE(w.service->registered());
    CHECK(w.steam.closed == 1);
    w.now = w.now + kSteamVrReconnectS;
    CHECK(w.connect());
    CHECK(w.steam.opened == 2);
}

TEST_CASE("app exit closes the session and leaves the registration") {
    World w;
    w.service->start(true);
    w.steam.calls.clear();
    w.service->shutdown();
    w.service->shutdown();
    CHECK(w.steam.closed == 1);
    CHECK(w.steam.calls.empty());
    CHECK(fs::exists(w.config / kOpenVrManifestName));
    w.service->on_config_update({{"gui_openvr_autostart", false}});
    CHECK(fs::exists(w.config / kOpenVrManifestName));
    CHECK_FALSE(w.service->poll_quit_event());
}

TEST_CASE("the OpenVR library comes from the overlay's folder, then from SteamVR") {
    if (os::kIsMac) {
        CHECK(openvr_library_paths().empty());
        CHECK_THROWS_AS(open_openvr(), OpenVrLibraryMissing);
        return;
    }
    const TempDir tmp("etvr-openvr-");
    const std::string home = paths::to_utf8(tmp.path());
    for (const char* name : {"HOME", "LOCALAPPDATA", "XDG_CONFIG_HOME"}) os::set_env(name, home);
    REQUIRE(openvr_library_paths().size() == 1);
    CHECK(fs::exists(openvr_library_paths()[0]));  // the repository's overlay/
    // Without SteamVR the real library says so
    CHECK_THROWS_WITH_AS(open_openvr(), "InitError_Init_PathRegistryNotFound", OpenVrInitError);

    fs::create_directories(tmp.path() / "openvr");
    paths::atomic_write(tmp.path() / "openvr" / "openvrpaths.vrpath", R"({"runtime":["/steam/SteamVR", 5]})");
    const auto files = openvr_library_paths();
    REQUIRE(files.size() == 2);
    CHECK(paths::to_utf8(files[1]).starts_with("/steam/SteamVR"));
    CHECK(files[1].filename() == files[0].filename());
}
