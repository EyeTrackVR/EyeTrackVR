// Which OpenXR runtime and apps there are, and whether foveated rendering can work here
#include <algorithm>
#include <map>

#include <nlohmann/json.hpp>

#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "vr/foveation_support.hpp"
#include "vr/xr_apps.hpp"
#include "vr/xr_runtime.hpp"

using namespace etvr;
namespace fs = std::filesystem;
using private_files::TempDir;
using xr_runtime::Kind;

namespace {

// Exactly as the layer's status.cpp writes it
const std::string kReport =
    R"({"version":1,"pid":4242,"exe":"C:\\Games\\DCS World\\bin\\DCS.exe","app":"DCS \"World\"",)"
    R"("engine":"","runtime":"VirtualDesktopXR","system":"Quest 3","graphics":"d3d11","eye_gaze_enabled":true,)"
    R"("quad_views_requested":false,"gaze_source":"etvr","gaze_published":true,"supports_reported":null,)"
    R"("qvf":true,"qvf_gaze_reads":120,"app_gaze_reads":0,"last_gaze_unix_ms":1796000382975,)"
    R"("updated_unix_ms":1796000382975})"
    "\n";

void write_report(const fs::path& dir, const std::string& key, int pid, const std::string& exe, int updated) {
    auto data = nlohmann::json::parse(kReport);
    data["pid"] = pid;
    data["exe"] = exe;
    data["updated_unix_ms"] = updated;
    paths::atomic_write(dir / (key + ".json"), data.dump());
}

std::vector<std::string> files_in(const fs::path& dir) {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(dir)) names.push_back(paths::to_utf8(entry.path().filename()));
    std::sort(names.begin(), names.end());
    return names;
}

}  // namespace

TEST_CASE("the layer's report is read as it writes it") {
    const auto app = xr_apps::parse(kReport, "4242-2");
    REQUIRE(app);
    CHECK(app->pid == 4242);
    CHECK(app->key == "4242-2");
    CHECK(app->name() == "DCS \"World\"");
    CHECK(app->exe_name() == "dcs.exe");
    CHECK(app->runtime == "VirtualDesktopXR");
    CHECK(app->graphics == "d3d11");
    CHECK(app->gaze_source == xr_apps::kGazeEtvr);
    CHECK(app->eye_gaze_enabled);
    CHECK_FALSE(app->supports_reported);
    CHECK(app->qvf);
    CHECK(app->qvf_gaze_reads == 120);
    CHECK(app->gaze_recent(1796000382975 + 3000));
    CHECK_FALSE(app->gaze_recent(1796000382975 + 3001));

    CHECK_FALSE(xr_apps::parse(R"({"version":2,"pid":1})"));
    CHECK_FALSE(xr_apps::parse(R"({"version":1,"pid":"1"})"));
    CHECK_FALSE(xr_apps::parse("{truncated"));
    // Wrong types leave the defaults, and a name in another encoding is no reason to miss the game
    const auto odd = xr_apps::parse("{\"version\":1,\"pid\":7,\"app\":\"\x83Q\x81[\",\"qvf\":1,\"qvf_gaze_reads\":true,\"exe\":\"D:\\\\x\\\\G.exe\"}");
    REQUIRE(odd);
    CHECK(odd->app.find('Q') != std::string::npos);
    CHECK_FALSE(odd->qvf);
    CHECK(odd->qvf_gaze_reads == 0);
    CHECK(xr_apps::parse(R"({"version":1,"pid":7})")->name() == "pid 7");
    CHECK(xr_apps::parse(R"({"version":1,"pid":7,"supports_reported":false})")->supports_reported == false);
}

TEST_CASE("only live processes count, and stale reports are removed") {
    const TempDir tmp("etvr-xr-");
    write_report(tmp.path(), "10-1", 10, "C:\\Games\\a.exe", 1);
    write_report(tmp.path(), "11-1", 11, "/games/x", 5);
    write_report(tmp.path(), "20-1", 20, "C:\\Games\\b.exe", 2);  // crashed
    write_report(tmp.path(), "30-1", 30, "C:\\Games\\c.exe", 3);  // its pid now belongs to another program
    paths::atomic_write(tmp.path() / "40-1.json", "\xff not json");
    paths::atomic_write(tmp.path() / "50-1.json", std::string(xr_apps::kMaxFileBytes + 1, ' '));
    const std::map<int, std::string> exes = {{10, "c:/games\\A.EXE"}, {11, "/games/x (deleted)"}, {30, "C:\\Windows\\notepad.exe"}};
    xr_apps::ReadOptions options;
    options.alive = [&](int pid) { return exes.count(pid) > 0; };
    options.exe_of = [&](int pid) { return exes.at(pid); };
    options.keep_unseen_a_day = false;
    const auto apps = xr_apps::read_apps(tmp.path(), options);
    REQUIRE(apps.size() == 2);
    CHECK(apps[0].pid == 11);
    CHECK(apps[1].pid == 10);
    CHECK(files_in(tmp.path()) == std::vector<std::string>{"10-1.json", "11-1.json", "40-1.json", "50-1.json"});
    CHECK(xr_apps::read_apps(tmp.path() / "none", options).empty());
}

TEST_CASE("Linux keeps reports it can't place until a day old") {
    // A game in another PID namespace (Flatpak Steam) has a pid that means nothing here
    const TempDir tmp("etvr-xr-");
    write_report(tmp.path(), "7-1", 7, "/games/a", 1);
    write_report(tmp.path(), "8-1", 8, "/games/b", 1);
    fs::last_write_time(tmp.path() / "8-1.json", fs::file_time_type::clock::now() - std::chrono::hours(24) - std::chrono::minutes(1));
    xr_apps::ReadOptions options;
    options.alive = [](int) { return false; };
    options.keep_unseen_a_day = true;
    CHECK(xr_apps::read_apps(tmp.path(), options).empty());
    CHECK(files_in(tmp.path()) == std::vector<std::string>{"7-1.json"});
}

TEST_CASE("the app in the headset is the one reading gaze") {
    xr_apps::XrApp idle, served, reading;
    idle.pid = 1;
    served.pid = 2;
    served.gaze_source = xr_apps::kGazeEtvr;
    reading = served;
    reading.pid = 3;
    reading.last_gaze_unix_ms = 9000;
    CHECK(xr_apps::foreground({idle, served, reading}, 10000)->pid == 3);
    CHECK(xr_apps::foreground({idle, served, reading}, 20000)->pid == 2);
    CHECK(xr_apps::foreground({idle}, 10000)->pid == 1);
    CHECK(xr_apps::foreground({}, 10000) == nullptr);

    xr_apps::XrApp same = served;
    same.pid = 1;
    const std::vector<xr_apps::XrApp> apps = {idle, same, served};
    CHECK(xr_apps::for_pid(apps, 1) == &apps[1]);
    CHECK(xr_apps::for_pid(apps, 9) == nullptr);
}

TEST_CASE("the Linux runtime search follows the loader's order") {
    const auto env_of = [](std::map<std::string, std::string> env) {
        return [env](const char* name) { return env.count(name) ? env.at(name) : std::string(); };
    };
    CHECK(xr_runtime::linux_candidates(env_of({{"HOME", "/home/u"}, {"XDG_CONFIG_DIRS", "/opt/xdg::/etc/xdg"}}), "x86_64") ==
          std::vector<std::string>{
              "/home/u/.config/openxr/1/active_runtime.x86_64.json",
              "/home/u/.config/openxr/1/active_runtime.json",
              "/opt/xdg/openxr/1/active_runtime.x86_64.json",
              "/opt/xdg/openxr/1/active_runtime.json",
              "/etc/xdg/openxr/1/active_runtime.x86_64.json",
              "/etc/xdg/openxr/1/active_runtime.json",
              "/etc/openxr/1/active_runtime.x86_64.json",
              "/etc/openxr/1/active_runtime.json",
          });
    CHECK(xr_runtime::linux_candidates(env_of({{"XDG_CONFIG_HOME", "/c"}}), "aarch64")[0] == "/c/openxr/1/active_runtime.aarch64.json");

    const auto missing = xr_runtime::active_runtime(env_of({{"XR_RUNTIME_JSON", "/nowhere/steamxr.json"}}));
    REQUIRE(missing);
    CHECK_FALSE(missing->exists);
    if (os::kIsLinux) {
        const TempDir tmp("etvr-xr-");
        fs::create_directories(tmp.path() / "openxr/1");
        paths::atomic_write(tmp.path() / "monado.json", R"({"runtime":{"library_path":"libopenxr_monado.so"}})");
        fs::create_symlink(tmp.path() / "monado.json", tmp.path() / "openxr/1/active_runtime.json");
        const auto active = xr_runtime::active_runtime(env_of({{"XDG_CONFIG_HOME", paths::to_utf8(tmp.path())}}));
        REQUIRE(active);
        CHECK(active->manifest == paths::to_utf8(fs::canonical(tmp.path() / "monado.json")));
        CHECK(active->name == "Monado");
        CHECK(active->kind == Kind::Monado);
        CHECK(active->exists);
    }
}

TEST_CASE("runtimes are named and told apart") {
    struct Case {
        const char *manifest, *content, *name;
        Kind kind;
    };
    const Case cases[] = {
        {"C:\\Program Files\\Virtual Desktop Streamer\\OpenXR\\virtualdesktop-openxr.json", "{}", "Virtual Desktop (VDXR)", Kind::Vdxr},
        {"C:\\Steam\\steamapps\\common\\SteamVR\\steamxr_win64.json", R"({"runtime": {"name": "SteamVR"}})", "SteamVR", Kind::SteamVr},
        {"/usr/share/openxr/1/openxr_x.json", R"({"runtime": {"library_path": "../lib/WiVRn/libopenxr.so"}})", "WiVRn", Kind::Wivrn},
        {"/opt/x/runtime.json", R"({"runtime": {"name": "Acme XR"}})", "Acme XR", Kind::Other},
        {"/opt/x/runtime.json", "{\"runtime\": {\"name\": \"Acme\xff XR\"}}", "Acme\xEF\xBF\xBD XR", Kind::Other},  // as Python reads it
        {"C:\\x\\acme.json", "not json", "acme.json", Kind::Other},
        {"/opt/x/acme.json", "[]", "acme.json", Kind::Other},
    };
    for (const Case& c : cases) {
        CAPTURE(c.manifest);
        const auto runtime = xr_runtime::describe(c.manifest, [&](const std::string&) { return std::string(c.content); });
        CHECK(runtime.name == c.name);
        CHECK(runtime.kind == c.kind);
        CHECK(runtime.exists);
    }
}

TEST_CASE("foveated rendering is offered only where the gaze can reach something") {
    using foveation_support::Machine;
    using foveation_support::supported_on;
    const auto linux_pc = [](bool source, bool driver, bool layer) { return Machine{false, true, source, driver, layer}; };
    CHECK(supported_on({true, false, false, false, false}));  // PimaxMagic4All and Quad-Views-Foveated need neither
    CHECK(supported_on(linux_pc(true, false, false)));
    CHECK(supported_on(linux_pc(false, true, false)));
    CHECK(supported_on(linux_pc(false, false, true)));
    CHECK_FALSE(supported_on(linux_pc(false, false, false)));
    CHECK_FALSE(supported_on({false, false, true, true, true}));  // macOS, a Steam Frame

    Settings settings;
    CHECK(foveation_support::enabled(settings) == foveation_support::supported());
    settings.gui_foveation_gaze = false;
    CHECK_FALSE(foveation_support::enabled(settings));

    using foveation_support::other_openxr_runtime;
    using xr_runtime::Runtime;
    CHECK(other_openxr_runtime(std::nullopt).empty());
    CHECK(other_openxr_runtime(Runtime{"x", "SteamVR", Kind::SteamVr, true}).empty());
    CHECK(other_openxr_runtime(Runtime{"x", "VDXR", Kind::Vdxr, true}) == "VDXR");
    CHECK(other_openxr_runtime(Runtime{"x", "VDXR", Kind::Vdxr, false}).empty());  // uninstalled
}
