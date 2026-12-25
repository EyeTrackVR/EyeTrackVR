// The foveated rendering controller: off until enabled per game, remembered, live on/off and quality through the registry
#include <algorithm>
#include <thread>

#include "core/i18n.hpp"
#include "doctest.h"
#include "osc/foveation_gaze_sender.hpp"
#include "platform/private_files.hpp"
#include "vr/dfr.hpp"

using namespace etvr;
using namespace etvr::dfr;
namespace fs = std::filesystem;
using private_files::TempDir;

namespace {

const std::string kGame = "steam.app.823500";  // a Direct3D 11 OpenVR game with no foveation of its own
const std::string kAlyx = "steam.app.546560";  // it has
using Pids = std::vector<int>;
using Modes = std::vector<int64_t>;
constexpr int kMaximum = 1, kBalanced = 2, kMinimum = 3, kDebug = 4;

struct Link {  // the companion process, as the controller used it
    std::vector<bool> wanted;
    std::vector<Json> sent;
    uint64_t connection = 1;
    int stopped = 0;
};

struct FakeCompanion final : Companion {
    explicit FakeCompanion(std::shared_ptr<Link> link) : link(std::move(link)) {}
    std::shared_ptr<Link> link;
    void ensure(bool wanted) override { link->wanted.push_back(wanted); }
    void stop() override { ++link->stopped; }
    uint64_t connection() const override { return link->connection; }
    bool send(const Json& message) override {
        link->sent.push_back(message);
        return true;
    }
};

struct Writes final : Registry {  // keeps the "mode" writes in order
    MemoryRegistry values_now;
    Modes modes;
    std::optional<RegistryValue> get(Root root, const std::string& key, const std::string& name) const override {
        return values_now.get(root, key, name);
    }
    std::vector<std::pair<std::string, RegistryValue>> values(Root root, const std::string& key) const override {
        return values_now.values(root, key);
    }
    void set_dword(const std::string& key, const std::string& name, uint32_t value) override {
        values_now.set_dword(key, name, value);
        if (name == "mode") modes.push_back(value);
    }
    void set_string(const std::string&, const std::string&, const std::string&) override {}
    void remove(const std::string&, const std::string&) override {}
    std::optional<int64_t> now(const char* name) const { return get_int(Root::CurrentUser, kRegistryKey, name); }
};

// A PC with SteamVR and everything set up, and a game with Direct3D 11 and OpenVR
struct Pc {
    TempDir tmp{"etvr-dfr-"};
    fs::path tool = tmp.path() / "PimaxMagic4All";
    ConfigStore config{tmp.path()};
    Writes registry;
    std::shared_ptr<Link> link = std::make_shared<Link>();
    DfrDeps deps;
    double now = 100;
    bool steamvr = true, steamvr_installed = true, dfr_ui = false, system_ok = true, gaze = true, quad_views = true, other_runtime = false;
    bool driver = false, supported = true;
    bool loads = true;     // MagicAttach works
    bool in_use = true;    // the game renders through the injected DLLs
    bool readable = true;  // its modules can be listed
    std::set<std::string> modules{"d3d11.dll", "openvr_api.dll"};
    std::set<int> injected;
    std::string tracker;
    std::vector<xr_apps::XrApp> xr;
    Pids attaches;
    std::unique_ptr<DfrController> controller;

    Pc() {
        i18n::init("en");
        fs::create_directories(tool);
        for (const char* name : kToolFiles) paths::atomic_write(tool / name, name);
        config.update({{"gui_dfr_tool_dir", paths::to_utf8(tool)}});
        deps.registry = &registry;
        deps.companion = [this](Companion::OnMessage) { return std::make_unique<FakeCompanion>(link); };
        deps.attach = [this](const fs::path&, int pid) {
            attaches.push_back(pid);
            if (loads) injected.insert(pid);
            return true;
        };
        deps.supported = [this] { return supported; };
        deps.steamvr_installed = [this] { return steamvr_installed; };
        deps.steamvr_running = [this] { return steamvr; };
        deps.dfr_ui_running = [this] { return dfr_ui; };
        deps.other_runtime = [this] { return other_runtime; };
        deps.driver_registered = [this] { return driver; };
        deps.quad_views_installed = [this] { return quad_views; };
        deps.system_files_ok = [this](const fs::path&) { return system_ok; };
        deps.gaze_ready = deps.xr_gaze_ready = [this] { return gaze; };
        deps.modules = [this](int pid) -> std::optional<std::set<std::string>> {
            if (!readable) return std::nullopt;
            auto all = modules;
            if (injected.count(pid)) all.insert("libmagicd3d1164.dll");
            if (injected.count(pid) && in_use) all.insert("libpvrclient64.dll");
            return all;
        };
        deps.tracking = [this](const std::string&) { return tracker; };
        deps.xr_apps = [this] { return xr; };
        deps.run_on_ui = [](const std::function<void()>& work) { work(); };
        deps.clock = [this] { return now; };
        deps.release_build = false;
        deps.process_check_s = deps.tool_check_s = deps.xr_check_s = deps.system_check_s = deps.log_read_s = 0;
    }
    ~Pc() { set_vertical_flip(false); }

    DfrController& c() {
        if (!controller) controller = std::make_unique<DfrController>(config, deps);
        return *controller;
    }
    void restart() { controller.reset(); }
    Status scene(int pid, const std::string& key = kGame, const std::string& name = "Half-Life: Alyx", const std::string& exe = "") {
        c().on_monitor_message({{"type", "scene"}, {"pid", pid}, {"key", key}, {"name", name}, {"exe", exe}});
        return c().status();
    }
    void set(DfrController::GameChange change, const std::string& key = kGame) { c().set_game(key, change); }
    Status enable(bool on = true, const std::string& key = kGame) {
        DfrController::GameChange change;
        change.enabled = on;
        set(change, key);
        return c().status();
    }
    void quality(const std::string& mode) {
        DfrController::GameChange change;
        change.mode = mode;
        set(change);
    }
    Status method(Method method, const std::string& key) {
        DfrController::GameChange change;
        change.method = method;
        set(change, key);
        return c().status();
    }
    Json saved(const std::string& key = kGame) { return config.get()->settings.gui_dfr_games.value(key, Json()); }
};

xr_apps::XrApp xr_app(int pid = 200, const std::string& runtime = "VirtualDesktopXR") {
    xr_apps::XrApp app;
    app.pid = pid;
    app.app = "Some Game";
    app.runtime = runtime;
    app.graphics = "d3d11";
    app.gaze_source = xr_apps::kGazeEtvr;
    return app;
}
xr_apps::XrApp with_quad_views(xr_apps::XrApp app) {
    app.qvf = true;
    app.qvf_gaze_reads = 5;
    app.last_gaze_unix_ms = xr_apps::unix_ms() - 100;
    return app;
}

}  // namespace

// ---- Injected games

TEST_CASE("without SteamVR or a choice for the game nothing is touched") {
    Pc pc;
    pc.steamvr = false;
    CHECK(pc.c().tick().state == State::SteamVrOff);
    pc.steamvr = true;
    const Status status = pc.scene(100);
    CHECK(status.state == State::Off);
    CHECK(status.game_name == "Half-Life: Alyx");
    CHECK_FALSE(status.enabled);
    CHECK(status.mode == "balanced");
    CHECK(pc.c().running_game() == "Half-Life: Alyx");
    CHECK(pc.registry.values_now.keys.empty());
    CHECK(pc.attaches.empty());
}

TEST_CASE("an enabled game is attached once, and its quality is live") {
    Pc pc;
    pc.scene(100);
    CHECK(pc.enable().state == State::Attaching);
    CHECK(pc.c().tick().state == State::Attached);
    CHECK(pc.attaches == Pids{100});
    CHECK(pc.registry.modes == Modes{kBalanced});
    CHECK(pc.saved() == Json{{"enabled", true}, {"mode", "balanced"}, {"name", "Half-Life: Alyx"}});
    CHECK(fs::exists(pc.config.file()));

    pc.quality("maximum");
    pc.quality("ludicrous");  // ignored
    CHECK(pc.enable(false).state == State::Off);
    CHECK(pc.enable().state == State::Attached);  // the same process: already injected
    for (int i = 0; i < 3; ++i) pc.c().tick();
    CHECK(pc.attaches == Pids{100});
    CHECK(pc.registry.modes == Modes{kBalanced, kMaximum, kModeOff, kMaximum});

    // Changed behind our back, e.g. by DFR-UI
    pc.registry.values_now.set_dword(kRegistryKey, "mode", kDebug);
    pc.c().tick();
    CHECK(pc.registry.now("mode") == kMaximum);
}

TEST_CASE("the settings are in the registry before the game is attached") {
    Pc pc;
    pc.registry.values_now.set_dword(kRegistryKey, "ignore_eye_tracking", 1);
    pc.registry.values_now.set_dword(kRegistryKey, "invert_y_axis", 1);
    bool seen = false;
    pc.deps.attach = [&](const fs::path&, int) {
        seen = pc.registry.now("ignore_eye_tracking") == 0 && pc.registry.now("invert_y_axis") == 0 && pc.registry.now("mode") == kMinimum;
        return true;
    };
    pc.scene(100);
    DfrController::GameChange change;
    change.enabled = true;
    change.mode = "minimum";
    pc.set(change);
    CHECK(seen);

    pc.c().on_monitor_message({{"type", "hmd"}, {"left", {-1.5, 1.25, -1.2, 1.0}}});
    const double up = pm4a_bias().up_tan;
    change = {};
    change.invert_y = true;  // per game, live; the gaze sent is corrected for it
    pc.set(change);
    CHECK(pc.registry.now("invert_y_axis") == 1);
    CHECK(pc.c().status().invert_y);
    CHECK(pm4a_bias().up_tan != up);
}

TEST_CASE("a remembered game is attached again after its restart, others stay off") {
    Pc pc;
    pc.scene(100);
    pc.enable();
    CHECK(pc.scene(0).state == State::NoGame);
    CHECK(pc.registry.modes.back() == kModeOff);
    CHECK(pc.c().running_game().empty());
    CHECK(pc.scene(100).state == State::Attached);  // the same process again
    CHECK(pc.attaches == Pids{100});
    pc.scene(200);
    CHECK(pc.attaches == Pids{100, 200});
    CHECK(pc.scene(300, "steam.app.111", "Other Game").state == State::Off);
    CHECK(pc.registry.modes.back() == kModeOff);
    CHECK(pc.attaches == Pids{100, 200});
}

TEST_CASE("a restarted app finds the game injected") {
    Pc pc;
    pc.registry.values_now.set_dword(kRegistryKey, "mode", kMaximum);
    CHECK(pc.scene(100).state == State::Off);
    CHECK(pc.registry.modes.empty());  // left by DFR-UI for a game never injected
    pc.restart();
    pc.injected = {100};
    pc.scene(100);  // off in the app, but the last run left it foveated
    CHECK(pc.registry.modes == Modes{kModeOff});
    pc.restart();
    pc.config.update({{"gui_dfr_games", {{kGame, {{"enabled", true}, {"mode", "minimum"}}}}}});
    CHECK(pc.scene(100).state == State::Attached);
    CHECK(pc.registry.now("mode") == kMinimum);
    CHECK(pc.attaches.empty());
}

TEST_CASE("nothing is attached before the gaze output is up") {
    Pc pc;
    pc.gaze = false;
    pc.scene(100);
    CHECK(pc.enable().state == State::GazeOff);
    CHECK(pc.attaches.empty());
    CHECK(pc.registry.values_now.keys.empty());
    pc.gaze = true;
    pc.c().tick();
    CHECK(pc.attaches == Pids{100});
    pc.gaze = false;  // going away later does not undo a loaded game
    CHECK(pc.c().tick().state == State::Attached);
}

TEST_CASE("an injected game counts as on once it uses the DLLs") {
    Pc pc;
    pc.loads = pc.in_use = false;
    pc.scene(100);
    CHECK(pc.enable().state == State::Attaching);
    pc.injected.insert(100);
    CHECK(pc.c().tick().state == State::Attaching);
    pc.now += 16;
    CHECK(pc.c().tick().state == State::Idle);
    CHECK(pc.registry.now("mode") == kBalanced);  // kept, in case it starts late
    pc.in_use = true;
    CHECK(pc.c().tick().tracking.empty());
    pc.tracker = "VRChat OSC (EyeTrackVR)";
    const Status status = pc.c().tick();
    CHECK(status.state == State::Attached);
    CHECK(status.tracking == pc.tracker);
    pc.readable = false;  // stays as it was
    CHECK(pc.c().tick().state == State::Attached);
    CHECK(pc.attaches == Pids{100});
}

TEST_CASE("a failed attach is not repeated until the user asks") {
    Pc pc;
    pc.loads = false;
    pc.scene(100);
    pc.enable();
    pc.now += 16;
    CHECK(pc.c().tick().state == State::AttachFailed);
    CHECK(pc.registry.now("mode") == kBalanced);  // kept: the DLLs may load late
    pc.c().tick();
    CHECK(pc.attaches == Pids{100});
    pc.c().retry_attach();
    CHECK(pc.attaches == Pids{100, 100});
    CHECK(pc.c().status().state == State::Attaching);

    Pc other;  // MagicAttach itself does not start
    other.deps.attach = [&](const fs::path&, int pid) {
        other.attaches.push_back(pid);
        return false;
    };
    other.scene(100);
    other.enable();
    CHECK(other.c().tick().state == State::AttachFailed);
    CHECK(other.attaches == Pids{100});
    CHECK(other.registry.now("mode") == kModeOff);
}

TEST_CASE("a game that can't be looked into is trusted after MagicAttach ran") {
    Pc pc;
    pc.readable = false;  // e.g. it runs elevated
    pc.scene(100);
    pc.enable();
    CHECK(pc.c().tick().state == State::Attached);
    pc.scene(0);
    CHECK(pc.scene(100).state == State::Attached);
    CHECK(pc.attaches == Pids{100});
}

TEST_CASE("games with their own way are never injected, unless the user says so") {
    Pc pc;
    pc.config.update({{"gui_dfr_games", {{kAlyx, {{"enabled", true}, {"mode", "maximum"}}}}}});
    const Status alyx = pc.scene(100, kAlyx);
    CHECK(alyx.state == State::Native);
    CHECK(alyx.method == Method::Native);
    CHECK(alyx.method_choice == Method::Auto);

    pc.modules = {"d3d11.dll", "openxr_loader.dll"};
    pc.scene(200, "steam.app.999");
    CHECK(pc.enable(true, "steam.app.999").state == State::OpenXr);
    pc.quad_views = false;
    pc.c().recheck_setup();
    CHECK(pc.c().status().state == State::NeedsQuadViews);
    CHECK_FALSE(pc.c().panel_state(pc.c().status()).note.empty());
    pc.modules = {"vulkan-1.dll", "openvr_api.dll"};
    const Status vulkan = pc.scene(300, "steam.app.998");
    CHECK(vulkan.state == State::Renderer);
    CHECK(vulkan.detail == "Vulkan");
    CHECK(pc.attaches.empty());
    CHECK(pc.registry.values_now.keys.empty());

    pc.modules = {"d3d11.dll", "openvr_api.dll"};
    pc.scene(100, kAlyx);
    pc.method(Method::Inject, kAlyx);
    CHECK(pc.c().tick().state == State::Attached);
    CHECK(pc.saved(kAlyx)["method"] == "inject");
    CHECK(pc.method(Method::None, kAlyx).state == State::Disabled);
    CHECK(pc.registry.now("mode") == kModeOff);
    CHECK(pc.method(Method::Auto, kAlyx).state == State::Native);
    CHECK_FALSE(pc.saved(kAlyx).contains("method"));  // automatic is not stored
}

TEST_CASE("the method follows a starting game, then settles") {
    Pc pc;
    pc.modules = {"vulkan-1.dll"};
    pc.scene(100);
    CHECK(pc.enable().state == State::Renderer);
    pc.now += 5;
    pc.modules = {"vulkan-1.dll", "d3d11.dll", "openvr_api.dll"};
    CHECK(pc.c().tick().method == Method::Inject);
    CHECK(pc.attaches == Pids{100});
    pc.now += 6;
    pc.modules = {"vulkan-1.dll"};
    CHECK(pc.c().tick().method == Method::Inject);
}

TEST_CASE("anti-cheat games are never attached") {
    Pc pc;
    pc.scene(100, "steam.app.438100", "VRChat");
    const Status vrchat = pc.enable(true, "steam.app.438100");
    CHECK(vrchat.state == State::Blocked);
    CHECK(vrchat.detail.find("Easy Anti-Cheat") != std::string::npos);
    const fs::path game = pc.tmp.path() / "SomeGame";
    fs::create_directories(game / "EasyAntiCheat");
    fs::create_directories(game / "bin");
    pc.scene(101, "steam.app.222", "EAC Game", paths::to_utf8(game / "bin" / "game.exe"));
    CHECK(pc.enable(true, "steam.app.222").state == State::Blocked);
    CHECK(pc.attaches.empty());
    CHECK(pc.registry.modes.empty());
}

TEST_CASE("the automatic switch needs a real look for anti-cheat, and a saved choice wins") {
    Pc pc;
    pc.config.update({{"gui_dfr_auto_enable", true}});
    CHECK(pc.scene(100).state == State::Off);  // unknown executable
    CHECK_FALSE(pc.c().status().enabled);
    CHECK(pc.scene(101, kGame, "", paths::to_utf8(pc.tmp.path() / "missing" / "game.exe")).state == State::Off);
    CHECK(pc.attaches.empty());
    fs::create_directories(pc.tmp.path() / "Some Game");
    CHECK(pc.scene(102, kGame, "", paths::to_utf8(pc.tmp.path() / "Some Game" / "game.exe")).state == State::Attaching);
    CHECK(pc.enable(false).state == State::Off);
    pc.scene(103);
    CHECK(pc.enable().state == State::Attaching);  // the user's own switch works without that look
}

TEST_CASE("setup comes before games") {
    Pc pc;
    pc.system_ok = false;
    pc.scene(100);
    CHECK(pc.enable().state == State::NeedsSystemFiles);
    pc.steamvr = false;
    CHECK(pc.c().tick().state == State::NeedsSystemFiles);  // shown while SteamVR is closed
    pc.steamvr = pc.system_ok = pc.dfr_ui = true;
    pc.scene(100);
    CHECK(pc.c().tick().state == State::DfrUiRunning);
    pc.dfr_ui = false;
    pc.quad_views = false;
    pc.steamvr = false;
    CHECK_FALSE(pc.c().tick().quad_views);  // Set up offers it without a game
    CHECK(pc.attaches.empty());
}

TEST_CASE("nothing polls SteamVR until the tool is set up") {
    Pc pc;
    pc.config.update({{"gui_vr_dashboard", false}, {"gui_dfr_tool_dir", paths::to_utf8(pc.tmp.path() / "missing")}});
    int polls = 0;
    pc.deps.steamvr_running = [&] { return ++polls > 0; };
    CHECK(pc.c().tick().state == State::ToolMissing);
    CHECK(polls == 0);
    CHECK(pc.link->wanted == std::vector<bool>{false});
    pc.c().set_scene_wanted(true);  // background mode needs the game
    pc.c().tick();
    CHECK(pc.link->wanted.back());
    pc.c().set_tool_dir(paths::to_utf8(pc.tool));
    CHECK(pc.c().status().state == State::NoGame);
    CHECK(pc.link->wanted.back());
    CHECK(paths::from_utf8(pc.config.get()->settings.gui_dfr_tool_dir) == pc.c().tool_dir());
}

TEST_CASE("junk from the companion and SteamVR's own scenes are no games") {
    Pc pc;
    CHECK(pc.scene(50, "system.vrdashboard", "Dashboard").state == State::NoGame);
    pc.enable(true, "system.vrdashboard");
    CHECK(pc.config.get()->settings.gui_dfr_games.empty());
    pc.scene(100);
    pc.c().on_monitor_message({{"type", "scene"}, {"pid", "soon"}, {"key", nullptr}});
    CHECK(pc.c().status().state == State::NoGame);
    pc.c().on_monitor_message(Json::array({1}));
    pc.c().on_monitor_message({{"type", 5}});
}

TEST_CASE("stopping turns a running game back to full rendering") {
    Pc pc;
    pc.scene(100);
    pc.c().stop();
    CHECK(pc.registry.modes.empty());
    CHECK(pc.link->stopped > 0);
    pc.restart();
    pc.scene(100);
    pc.enable();
    pc.c().stop();
    CHECK(pc.registry.modes == Modes{kBalanced, kModeOff});
    pc.c().tick();
    pc.restart();
    CHECK(pc.registry.modes == Modes{kBalanced, kModeOff});
}

TEST_CASE("a release build has no debug view") {
    Pc pc;
    pc.deps.release_build = true;
    pc.config.update({{"gui_dfr_games", {{kGame, {{"enabled", true}, {"mode", "debug"}}}}}});
    CHECK(pc.c().game_settings(kGame).mode == kDefaultQuality);
    pc.quality("debug");
    CHECK(pc.c().game_settings(kGame).mode == kDefaultQuality);
    CHECK(pc.c().panel_state(pc.c().status()).qualities == std::vector<std::string>{"maximum", "balanced", "minimum"});
}

// ---- OpenXR games

TEST_CASE("an OpenXR game outside SteamVR shows through the layer's report") {
    Pc pc;
    pc.steamvr = false;
    pc.xr = {with_quad_views(xr_app())};
    Status status = pc.c().tick();
    CHECK(status.state == State::XrQuadViews);
    CHECK(status.xr_only);
    CHECK(status.game_name == "Some Game");
    CHECK(status.runtime == "VirtualDesktopXR");
    CHECK_FALSE(status.setup_needed);
    pc.c().set_tool_dir(paths::to_utf8(pc.tmp.path() / "missing"));  // the tool isn't needed for it
    status = pc.c().status();
    CHECK(status.state == State::XrQuadViews);
    CHECK(status.setup_needed);
    pc.xr.clear();
    CHECK(pc.c().tick().state == State::ToolMissing);
    CHECK(pc.registry.values_now.keys.empty());

    // It ends while it is looked at: what was seen first counts
    pc.restart();
    pc.xr = {with_quad_views(xr_app())};
    pc.deps.xr_apps = [&] { return std::exchange(pc.xr, {}); };
    status = pc.c().tick();
    CHECK(status.state == State::XrQuadViews);
    CHECK(status.setup_needed);
    CHECK(pc.c().tick().state == State::ToolMissing);
}

TEST_CASE("the layer in a SteamVR game proves OpenXR, one in another process does not") {
    Pc pc;
    pc.enable();
    pc.xr = {xr_app(999)};
    CHECK(pc.scene(100).state == State::Attaching);
    pc.xr = {xr_app(101, "SteamVR/OpenXR")};
    pc.xr[0].app_gaze_reads = 3;
    pc.xr[0].last_gaze_unix_ms = xr_apps::unix_ms() - 100;
    Status status = pc.scene(101);
    CHECK(status.state == State::XrGameGaze);
    CHECK(status.method == Method::OpenXr);
    CHECK_FALSE(status.xr_only);
    CHECK(pc.attaches == Pids{100});
    // SteamVR's eye tracking is EyeTrackVR's while its driver is registered there
    pc.xr[0].gaze_source = xr_apps::kGazeRuntime;
    CHECK(pc.c().tick().state == State::XrRuntimeGaze);
    pc.driver = true;
    CHECK(pc.c().tick().state == State::XrDriverGaze);
    pc.xr[0].runtime = "VirtualDesktopXR";  // a Quest Pro's own
    CHECK(pc.c().tick().state == State::XrRuntimeGaze);
}

TEST_CASE("a PC without SteamVR is only about OpenXR games") {
    Pc pc;
    pc.steamvr_installed = pc.quad_views = false;
    pc.config.update({{"gui_dfr_tool_dir", ""}});
    pc.deps.steamvr_running = []() -> bool { throw std::runtime_error("no SteamVR to look for"); };
    Status status = pc.c().tick();
    CHECK(status.state == State::NoGame);
    CHECK_FALSE(status.injection);
    CHECK_FALSE(status.quad_views);
    pc.quad_views = true;
    pc.xr = {with_quad_views(xr_app())};
    status = pc.c().tick();
    CHECK(status.state == State::XrQuadViews);
    CHECK_FALSE(status.setup_needed);
}

TEST_CASE("idle asks for a game, not SteamVR, while another runtime is active") {
    Pc pc;
    pc.steamvr = false;
    pc.other_runtime = true;
    CHECK(pc.c().tick().state == State::NoGame);
}

TEST_CASE("Linux shows OpenXR games and the panel without foveated rendering") {
    Pc pc;
    pc.deps.registry = nullptr;
    Status status = pc.c().tick();
    CHECK(status.state == State::NoGame);
    CHECK_FALSE(status.injection);
    CHECK(status.steamvr);
    CHECK(pc.link->wanted.back());
    CHECK(pc.link->sent.back()["dfr_supported"] == false);
    pc.config.update({{"gui_vr_dashboard", false}});
    pc.xr = {xr_app(200, "Monado")};
    pc.xr[0].app_gaze_reads = 4;
    pc.xr[0].last_gaze_unix_ms = xr_apps::unix_ms() - 100;
    status = pc.c().tick();
    CHECK(status.state == State::XrGameGaze);
    CHECK(status.xr_only);
    CHECK_FALSE(pc.link->wanted.back());
    pc.supported = false;  // a Steam Frame: even a report is not shown
    status = pc.c().tick();
    CHECK(status.state == State::Unsupported);
    CHECK_FALSE(pc.c().panel_state(status).dfr_supported);
}

// ---- The dashboard panel

TEST_CASE("the panel hears about every change once") {
    Pc pc;
    pc.scene(100);
    auto& sent = pc.link->sent;
    CHECK(sent.back()["dfr"] == Json{{"available", true}, {"enabled", false}, {"mode", "balanced"}, {"key", kGame}});
    CHECK(sent.back()["game"].get<std::string>().find("Half-Life: Alyx") != std::string::npos);
    for (const auto& [name, label] : sent.back()["labels"].items()) CHECK(label.get<std::string>().rfind("dashboard.", 0) != 0);
    const size_t count = sent.size();
    pc.c().tick();
    pc.c().tick();
    CHECK(sent.size() == count);
    pc.quality("maximum");
    CHECK(sent.size() == count + 1);
    CHECK(sent.back()["dfr"]["mode"] == "maximum");
    pc.link->connection = 2;  // a new companion knows nothing
    pc.c().tick();
    CHECK(sent.size() == count + 2);
    pc.link->connection = 0;
    pc.scene(100, kAlyx);
    CHECK(sent.size() == count + 2);
    pc.link->connection = 3;
    pc.c().tick();
    CHECK(sent.back()["dfr"]["available"] == false);  // it has its own way
    CHECK_FALSE(sent.back()["note"].get<std::string>().empty());
    pc.scene(101);
    CHECK(sent.back()["note"] == "");
    pc.config.update({{"gui_vr_dashboard", false}});
    const size_t before = sent.size();
    pc.scene(0);
    CHECK(sent.size() == before);
}

TEST_CASE("the panel's buttons run the app's handlers") {
    Pc pc;
    std::vector<std::string> done;
    bool refined = false;
    DfrController::PanelActions actions;
    actions.recalibrate = [&] { done.push_back("recalibrate"); };
    actions.recenter = [&] { done.push_back("recenter"); };
    actions.refine = []() { throw std::runtime_error("boom"); };  // logged, not raised
    actions.refine_state = [&] { return std::pair(true, refined); };
    CHECK_FALSE(pc.c().panel_state({}).refine_available);
    pc.c().set_panel_actions(actions);
    for (const char* name : {"refine", "recalibrate", "recenter", "format_disk"}) pc.c().on_monitor_message({{"type", "action"}, {"name", name}});
    CHECK(done == std::vector<std::string>{"recalibrate", "recenter"});

    pc.scene(100);
    CHECK(pc.link->sent.back()["refine"] == Json{{"available", true}, {"refined", false}});
    refined = true;
    pc.c().tick();
    CHECK(pc.link->sent.back()["refine"]["refined"] == true);
    actions.refine_state = []() -> std::pair<bool, bool> { throw std::runtime_error("boom"); };
    pc.c().set_panel_actions(actions);
    CHECK_FALSE(pc.c().panel_state({}).refine_available);
}

TEST_CASE("the panel's switch works for the game in front and brings the gaze output") {
    Pc pc;
    pc.config.update({{"gui_foveation_gaze", false}});
    pc.scene(100);
    const auto press = [&](const char* name, const std::string& key, Json value) {
        pc.c().on_monitor_message({{"type", "action"}, {"name", name}, {"key", key}, {"value", std::move(value)}});
    };
    press("dfr_enabled", "steam.app.999", true);  // no longer in front
    press("dfr_enabled", kGame, "yes");
    CHECK(pc.config.get()->settings.gui_dfr_games.empty());
    press("dfr_enabled", kGame, true);
    CHECK(pc.saved()["enabled"] == true);
    CHECK(pc.config.get()->settings.gui_foveation_gaze);
    press("dfr_mode", kGame, "minimum");
    press("dfr_mode", kGame, "ludicrous");
    CHECK(pc.saved()["mode"] == "minimum");
}

// ---- Its thread

TEST_CASE("the controller's thread handles the companion's messages, and what is left of an old one is dropped") {
    Pc pc;
    Companion::OnMessage say;
    pc.deps.companion = [&](Companion::OnMessage on_message) {
        say = std::move(on_message);
        return std::make_unique<FakeCompanion>(pc.link);
    };
    pc.deps.tick_s = 0.01;
    std::atomic<bool> steamvr{true};
    pc.deps.steamvr_running = [&] { return steamvr.load(); };
    const auto until = [&](const auto& condition) {
        for (const double end = now_s() + 5; now_s() < end; sleep_s(0.002)) {
            if (condition()) return true;
        }
        return false;
    };
    pc.c().start();
    say({{"type", "scene"}, {"pid", 77}, {"key", kGame}, {"name", "HL:A"}, {"exe", ""}});
    CHECK(until([&] { return pc.c().status().game_name == "HL:A"; }));
    std::thread user([&] {
        for (int i = 0; i < 50; ++i) pc.enable(i % 2 == 1);
    });
    for (int i = 0; i < 50; ++i) say({{"type", "scene"}, {"pid", 77 + i % 2}, {"key", kGame}, {"name", "HL:A"}});
    user.join();
    CHECK(until([&] { return pc.c().status().state == State::Attached; }));
    steamvr = false;
    CHECK(until([&] { return pc.c().status().state == State::SteamVrOff; }));
    CHECK(pc.c().running_game().empty());
    steamvr = true;
    CHECK(until([&] { return pc.c().status().state == State::NoGame; }));
    pc.c().stop();
    CHECK(pc.registry.modes.back() == kModeOff);
}

TEST_CASE("a hanging check does not hold up the app's exit") {
    Pc pc;
    Event entered, leave;
    pc.deps.tick_s = 0.001;
    pc.deps.steamvr_running = [&] {
        entered.set();
        return leave.wait_for(10);
    };
    pc.c().start();
    REQUIRE(entered.wait_for(5));
    CHECK(pc.c().status().state == State::SteamVrOff);  // never waits
    const double start = now_s();
    pc.c().stop();
    CHECK(now_s() - start < 3);
    CHECK(pc.link->stopped == 0);
    leave.set();
    pc.restart();
    CHECK(pc.link->stopped > 0);
}
