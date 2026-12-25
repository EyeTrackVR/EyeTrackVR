#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "osc/foveation_gaze_sender.hpp"
#include "osc/gaze_shared_memory.hpp"
#include "platform/os.hpp"
#include "vr/dfr.hpp"
#include "vr/foveation_support.hpp"
#include "vr/openvr_service.hpp"
#include "vr/quad_views.hpp"
#include "vr/steamvr_driver_registration.hpp"
#include "vr/xr_runtime.hpp"

namespace etvr {

using namespace dfr;

namespace {

namespace fs = std::filesystem;
const log::Logger logger("dfr");

// Among a game's modules once the injection worked
constexpr const char* kInjectedModules[] = {"libmagicd3d1164.dll", "libpvrclient64.dll"};
// Loaded by the injected code once the game's rendering really goes through it
constexpr const char* kActiveModule = "libpvrclient64.dll";

using Modules = std::set<std::string>;

struct Scene {
    int pid = 0;
    std::string key, name, exe;
};

// What is known about the game in front
struct Game {
    int pid = 0;
    std::string exe;
    double first_seen = 0;
    std::optional<std::string> blocked;  // the anti-cheat, once looked up
    std::optional<Method> method;        // detected; settles once the game has loaded its renderer
    std::string method_reason;
    bool injected = false;               // the DLLs were seen in its module list
    std::optional<double> injected_at;   // when they were first seen without being in use
    bool active = false;                 // its rendering goes through them
    std::optional<double> launched_at;   // when MagicAttach was started for it
    bool launch_failed = false;
    bool off_checked = false;            // a mode left on by an earlier run was cleared
    std::string tracking;
    double next_log_read = -std::numeric_limits<double>::infinity();
};

// The result of a check of files or processes, kept for some seconds
template <class T>
struct Cached {
    double at = -std::numeric_limits<double>::infinity();
    T value{};
    void drop() { at = -std::numeric_limits<double>::infinity(); }
};

const char* note_key(State state) {
    switch (state) {
        case State::Native:
        case State::XrGameGaze:
        case State::XrDriverGaze: return "dfr.note_native";
        case State::OpenXr: return "dfr.note_openxr";
        case State::NeedsQuadViews: return "dfr.note_needs_quad_views";
        case State::Blocked:
        case State::Renderer:
        case State::Disabled:
        case State::XrNoEyeTracking: return "dfr.note_none";
        case State::XrQuadViews: return "dfr.note_xr_quad_views";
        case State::XrQuadViewsNoGaze: return "dfr.note_xr_no_gaze";
        case State::XrRuntimeGaze: return "dfr.note_xr_runtime_gaze";
        case State::XrRestart: return "dfr.note_xr_restart";
        default: return nullptr;
    }
}

int quality_value(const std::string& name) {
    for (const Quality& quality : kQualities) {
        if (name == quality.name) return quality.value;
    }
    return kModeOff;
}

bool magic_attach(const fs::path& tool_dir, int pid) {
    process::SpawnOptions options;
    options.args = {paths::to_utf8(tool_dir / "MagicAttach_x64.exe"), "/pid", std::to_string(pid)};
    options.directory = tool_dir;
    try {
        process::spawn(options);
        return true;
    } catch (const std::system_error& e) {
        logger.warning("DFR: attaching to process {} failed ({})", pid, e.what());
        return false;
    }
}

// The block the OpenXR layer reads is there
bool xr_gaze_published() {
    if constexpr (os::kIsWindows) return gaze_output_ready();
    std::error_code ec;
    return fs::exists(gaze_shm::kName, ec);
}

DfrDeps complete(DfrDeps d) {
    if (!d.companion) d.companion = [](Companion::OnMessage on_message) { return make_companion(std::move(on_message)); };
    if (!d.attach) d.attach = magic_attach;
    if (!d.supported) d.supported = foveation_support::supported;
    if (!d.steamvr_installed) d.steamvr_installed = foveation_support::steamvr_installed;
    if (!d.steamvr_running) d.steamvr_running = vrserver_running;
    if (!d.dfr_ui_running) d.dfr_ui_running = [] { return process::running("dfr-ui").value_or(true); };
    if (!d.other_runtime) d.other_runtime = [] { return !foveation_support::other_openxr_runtime().empty(); };
    if (!d.driver_registered) {
        d.driver_registered = [] {
            const auto entries = steamvr_driver::registered_entries();
            return entries && !entries->empty();
        };
    }
    if (!d.quad_views_installed) d.quad_views_installed = [] { return quad_views::installed(); };
    if (!d.system_files_ok) d.system_files_ok = [](const fs::path& tool_dir) { return system_files_installed(tool_dir); };
    if (!d.gaze_ready) d.gaze_ready = gaze_output_ready;
    if (!d.xr_gaze_ready) d.xr_gaze_ready = xr_gaze_published;
    if (!d.modules) d.modules = process::modules_of;
    if (!d.tracking) d.tracking = [](const std::string& exe) { return tracking_from_log(exe); };
    if (!d.xr_apps) d.xr_apps = [] { return xr_apps::read_apps(); };
    return d;
}

std::string text_of(const Json& message, const char* name) {
    const auto found = message.find(name);
    return found != message.end() && found->is_string() ? found->get<std::string>() : "";
}

}  // namespace

DfrDeps::DfrDeps() : registry(os::kIsWindows ? &system_registry() : nullptr) {}

struct DfrController::Impl : std::enable_shared_from_this<DfrController::Impl> {
    Impl(ConfigStore& config, DfrDeps given) : config(config), deps(complete(std::move(given))) {
        status.state = deps.registry ? State::SteamVrOff : os::kIsLinux ? State::NoGame : State::Unsupported;  // until the first tick
        status.injection = deps.registry != nullptr;
        companion = deps.companion([this](Json message) {
            {
                std::lock_guard lock(queue_mutex);
                messages.emplace_back(generation, std::move(message));
            }
            wake.notify_all();
        });
    }

    // ---- Settings

    fs::path tool_dir() const {
        if (const std::string chosen = config.get()->settings.gui_dfr_tool_dir; !chosen.empty()) return paths::from_utf8(chosen);
        for (fs::path& candidate : default_tool_dirs()) {
            if (tool_missing_files(candidate).empty()) return std::move(candidate);
        }
        return {};
    }

    GameSettings game_settings(const std::string& key) const {
        const ConfigPtr now = config.get();
        const Json& games = now->settings.gui_dfr_games;
        const Json entry = games.is_object() && games.contains(key) && games[key].is_object() ? games[key] : Json::object();
        const auto flag = [&](const char* name, bool missing) {
            const auto found = entry.find(name);
            return found == entry.end() ? missing : found->is_boolean() && found->get<bool>();
        };
        GameSettings out;
        out.automatic = !entry.contains("enabled") && now->settings.gui_dfr_auto_enable;
        out.enabled = flag("enabled", out.automatic);
        const std::string mode = text_of(entry, "mode");
        const std::vector<std::string> modes = user_qualities(deps.release_build);
        if (std::find(modes.begin(), modes.end(), mode) != modes.end()) out.mode = mode;
        out.invert_y = flag("invert_y", false);
        out.method = parse_method(text_of(entry, "method")).value_or(Method::Auto);
        out.name = text_of(entry, "name");
        return out;
    }

    void set_game(const std::string& key, const GameChange& change) {
        if (!is_game_key(key)) return;
        Json games = config.get()->settings.gui_dfr_games;
        if (!games.is_object()) games = Json::object();
        Json& entry = games[key];
        if (!entry.is_object()) entry = Json::object();
        const std::vector<std::string> modes = user_qualities(deps.release_build);
        if (change.enabled) entry["enabled"] = *change.enabled;
        if (change.mode && std::find(modes.begin(), modes.end(), *change.mode) != modes.end()) entry["mode"] = *change.mode;
        if (change.invert_y) entry["invert_y"] = *change.invert_y;
        if (change.method == Method::Auto) {
            entry.erase("method");
        } else if (change.method) {
            entry["method"] = method_key(*change.method);
        }
        {
            std::lock_guard lock(view_mutex);
            if (key == scene.key && !scene.name.empty()) entry["name"] = scene.name;
        }
        if (!entry.contains("mode")) entry["mode"] = kDefaultQuality;
        config.update({{"gui_dfr_games", std::move(games)}}, true);
        tick();
    }

    // ---- Thread

    void run() {
        log::set_thread_name("DfrController");
        const auto guarded = [](const auto& work) {
            try {
                work();
            } catch (const std::exception& e) {
                logger.error("DFR controller tick failed: {}", e.what());
            }
        };
        double next_tick = now_s() + deps.tick_s;
        std::unique_lock lock(queue_mutex);
        while (!stopping) {
            if (!messages.empty()) {
                const auto [born, message] = std::move(messages.front());
                messages.pop_front();
                lock.unlock();
                guarded([&, born = born, &message = message] { on_message(message, born); });
                lock.lock();
            } else if (const double left = next_tick - now_s(); left > 0) {
                wake.wait_for(lock, std::chrono::duration<double>(left));
            } else {
                lock.unlock();
                guarded([&] { tick(); });
                next_tick = now_s() + deps.tick_s;
                lock.lock();
            }
        }
        lock.unlock();
        std::lock_guard last(tick_mutex);
        finish();
    }

    // Under tick_mutex: the user's switch lives in this app, so a running game goes back to full rendering
    void finish() {
        companion->stop();
        if (written_mode != kModeOff) write("mode", kModeOff);
    }

    // ---- The companion process

    void ensure_companion(bool wanted) {
        companion->ensure(wanted);
        if (companion_wanted && !wanted) {
            set_scene({});
            std::lock_guard lock(queue_mutex);
            ++generation;  // what it still said is out of date
        }
        companion_wanted = wanted;
    }

    void set_scene(Scene now) {
        std::lock_guard lock(view_mutex);
        scene = std::move(now);
    }

    // born: the generation of a queued message, nullopt for one given directly
    void on_message(const Json& message, std::optional<uint64_t> born) {
        if (!message.is_object()) return;
        const std::string type = text_of(message, "type");
        if (type == "scene" || type == "quit") {
            std::lock_guard lock(tick_mutex);
            {
                std::lock_guard queue(queue_mutex);
                if (born && *born != generation) return;
            }
            Scene now;
            if (const auto pid = message.find("pid"); type == "scene" && pid != message.end() && pid->is_number_integer()) now.pid = pid->get<int>();
            if (now.pid > 0) {
                now.key = text_of(message, "key");
                now.name = text_of(message, "name");
                now.exe = text_of(message, "exe");
            } else {
                now = {};
            }
            set_scene(std::move(now));
            if (type == "scene") tick_locked();
        } else if (type == "action") {
            on_panel_action(message);
        } else if (type == "hmd") {
            std::vector<double> edges;
            if (const auto left = message.find("left"); left != message.end() && left->is_array()) {
                for (const Json& edge : *left) edges.push_back(edge.is_number() ? edge.get<double>() : std::numeric_limits<double>::quiet_NaN());
            }
            set_headset_projection(edges);
        } else if (type == "error") {
            logger.info("SteamVR companion: {}", text_of(message, "message"));
        }
    }

    // ---- The panel

    bool dashboard_wanted() const { return config.get()->settings.gui_vr_dashboard; }

    dashboard::PanelState panel_state(const Status& s) const {
        dashboard::PanelState panel;
        for (const char* name : {"calibrate", "recenter", "recenter_wait", "refine", "refine_clear", "dfr_title", "dfr_on", "dfr_off",
                                 "gaze_marker"}) {
            panel.labels[name] = tr(std::string("dashboard.") + name);
        }
        panel.qualities = user_qualities(deps.release_build);
        for (const std::string& quality : panel.qualities) panel.labels["quality_" + quality] = tr("dfr.quality_" + quality);
        panel.game = !s.game_key.empty() ? tr("dfr.current_game", {{"name", s.game_name}}) : s.steamvr ? tr("dfr.no_game") : tr("dfr.steamvr_off");
        if (const char* note = note_key(s.state)) panel.note = tr(note);
        panel.dfr_supported = s.state != State::Unsupported && s.injection && deps.registry;
        std::function<std::pair<bool, bool>()> refine_state;
        {
            std::lock_guard lock(view_mutex);
            refine_state = actions.refine_state;
        }
        if (refine_state) {
            try {
                std::tie(panel.refine_available, panel.refine_refined) = refine_state();
            } catch (const std::exception& e) {
                logger.error("Could not read the expression refinement state: {}", e.what());
            }
        }
        panel.dfr_available = is_switchable(s.state);
        panel.dfr_enabled = s.enabled;
        panel.dfr_mode = s.mode;
        panel.dfr_key = s.game_key;
        return panel;
    }

    void send_panel_state(const Status& s) {
        const uint64_t connection = companion->connection();
        if (!connection || !dashboard_wanted()) return;
        dashboard::PanelState panel = panel_state(s);
        if (connection == sent_connection && panel == sent) return;
        if (!companion->send(to_json(panel))) return;
        sent_connection = connection;
        sent = std::move(panel);
    }

    void on_ui(std::function<void()> action) const {
        if (!action) return;
        deps.run_on_ui([action = std::move(action)] {
            try {
                action();
            } catch (const std::exception& e) {
                logger.error("Dashboard action failed: {}", e.what());
            }
        });
    }

    void on_panel_action(const Json& message) {
        const std::string name = text_of(message, "name"), key = text_of(message, "key");
        std::function<void()> handler;
        std::string current;
        {
            std::lock_guard lock(view_mutex);
            if (name == "recalibrate") handler = actions.recalibrate;
            if (name == "recenter") handler = actions.recenter;
            if (name == "refine") handler = actions.refine;
            current = scene.key;
        }
        if (handler) return on_ui(std::move(handler));
        if (key.empty() || key != current) return;  // the click was for a game that is no longer in front
        const auto value = message.find("value");
        if (value == message.end()) return;
        if (name == "dfr_enabled" && value->is_boolean()) {
            on_ui([weak = weak_from_this(), key, on = value->get<bool>()] {
                const auto self = weak.lock();
                if (!self) return;
                // The game needs the gaze output before it is attached
                if (on && !self->config.get()->settings.gui_foveation_gaze) self->config.update({{"gui_foveation_gaze", true}}, true);
                GameChange change;
                change.enabled = on;
                self->set_game(key, change);
            });
        } else if (name == "dfr_mode" && value->is_string()) {
            on_ui([weak = weak_from_this(), key, mode = value->get<std::string>()] {
                const auto self = weak.lock();
                if (!self || quality_value(mode) == kModeOff) return;
                GameChange change;
                change.mode = mode;
                self->set_game(key, change);
            });
        }
    }

    // ---- The registry, which the injected code watches

    void write(const char* name, int value) {
        try {
            deps.registry->set_dword(kRegistryKey, name, static_cast<uint32_t>(value));
            if (name == std::string_view("mode")) written_mode = value;
        } catch (const std::system_error& e) {
            logger.warning("DFR: could not write the foveation setting {} ({})", name, e.what());
        }
    }
    std::optional<int64_t> registry_value(const char* name) const { return deps.registry->get_int(Registry::Root::CurrentUser, kRegistryKey, name); }

    void apply_settings(const GameSettings& game_now) {
        // Also after something else changed them
        const auto hold = [&](const char* name, int value) {
            if (registry_value(name) != value) write(name, value);
        };
        hold("ignore_eye_tracking", 0);  // DFR-UI's "force fixed" would silently win
        hold("invert_y_axis", game_now.invert_y ? 1 : 0);
        hold("mode", quality_value(game_now.mode));
        set_vertical_flip(game_now.invert_y);  // the gaze sent to the tool is corrected differently then
    }

    // Never touches the key for someone who never turned it on here
    void apply_off(bool in_game) {
        if (written_mode != kModeOff) {
            write("mode", kModeOff);
        } else if (in_game && !game.off_checked) {
            // An earlier run of this app (or DFR-UI) may have left this game foveated
            game.off_checked = true;
            if (has_module() == true && registry_value("mode").value_or(kModeOff) != kModeOff) write("mode", kModeOff);
        }
    }

    // ---- Decisions. All under tick_mutex

    Status tick() {
        std::lock_guard lock(tick_mutex);
        return tick_locked();
    }

    Status tick_locked() {
        if (stopping) return current_status();
        modules_read = false;
        Status now = evaluate();
        send_panel_state(now);
        std::lock_guard lock(view_mutex);
        status = now;
        return now;
    }

    Status current_status() const {
        std::lock_guard lock(view_mutex);
        return status;
    }

    template <class T, class Check>
    const T& cached(Cached<T>& cache, double seconds, const Check& check) {
        const double now = deps.clock();
        if (now - cache.at >= seconds) {
            cache.value = check();
            cache.at = now;
        }
        return cache.value;
    }
    bool steamvr_runs() { return cached(steamvr_cache, deps.process_check_s, deps.steamvr_running); }
    bool quad_views_there() { return cached(quad_views_cache, deps.system_check_s, deps.quad_views_installed); }
    bool xr_gaze() { return cached(xr_gaze_cache, deps.process_check_s, deps.xr_gaze_ready); }

    // The game's DLLs, looked up at most once a tick
    const std::optional<Modules>& modules() {
        if (!modules_read) modules_now = deps.modules(game.pid);
        modules_read = true;
        return modules_now;
    }
    std::optional<bool> loaded(std::string_view dll) {
        const std::optional<Modules>& all = modules();
        return all ? std::optional(all->count(std::string(dll)) > 0) : std::nullopt;
    }
    std::optional<bool> has_module() {
        if (!modules()) return std::nullopt;
        return std::any_of(std::begin(kInjectedModules), std::end(kInjectedModules), [&](const char* dll) { return loaded(dll) == true; });
    }

    // With foveated rendering not usable the companion still runs for the panel, if that is on
    bool companion_for_panel() {
        const bool wanted = (dashboard_wanted() || scene_wanted) && steamvr_runs();
        ensure_companion(wanted);
        return wanted;
    }

    const std::vector<xr_apps::XrApp>& xr_list() {
        try {
            return cached(xr_cache, deps.xr_check_s, deps.xr_apps);
        } catch (const std::exception& e) {
            logger.debug("Could not read the OpenXR layer's reports: {}", e.what());
            static const std::vector<xr_apps::XrApp> none;
            return none;
        }
    }

    // This game's runtime eye tracking is EyeTrackVR's: it runs on SteamVR
    bool driver_feeds(const xr_apps::XrApp& app) {
        if (app.gaze_source != xr_apps::kGazeRuntime || xr_runtime::kind_of(app.runtime) != xr_runtime::Kind::SteamVr) return false;
        try {
            return cached(driver_cache, deps.system_check_s, deps.driver_registered);
        } catch (const std::exception& e) {
            logger.debug("Could not read SteamVR's driver list: {}", e.what());
            return false;
        }
    }

    // The OpenXR game in front, nullptr without one. Until the next look at the list
    const xr_apps::XrApp* foreground_xr() { return xr_apps::foreground(xr_list()); }

    // Fills in an OpenXR game seen only through the layer (no SteamVR game for it)
    void show_xr(Status& s, const xr_apps::XrApp& app, bool quad_views) {
        s.state = xr_state(app, quad_views, xr_gaze(), "", driver_feeds(app));
        s.game_name = app.name();
        const std::string exe = app.exe_name();
        s.game_key = "openxr:" + (exe.empty() ? s.game_name : exe);
        s.method = Method::OpenXr;
        s.quad_views = quad_views;
        s.xr_only = true;
        s.runtime = app.runtime;
    }

    Status evaluate() {
        Status s;
        if (!deps.registry) {  // no injection: OpenXR games only
            s.injection = false;
            s.steamvr = companion_for_panel();
            if (!deps.supported()) {
                s.state = State::Unsupported;  // a Steam Frame, macOS
            } else if (const xr_apps::XrApp* app = foreground_xr()) {
                show_xr(s, *app, true);
            }
            return s;
        }
        const auto& [tool, tool_complete] = cached(tool_cache, deps.tool_check_s, [&] {
            fs::path dir = tool_dir();
            const bool complete = tool_missing_files(dir).empty();
            return std::pair(std::move(dir), complete);
        });
        if (!cached(steamvr_installed_cache, deps.system_check_s, deps.steamvr_installed)) {
            // No OpenVR games for PimaxMagic4All then: OpenXR games on the active runtime only
            ensure_companion(false);
            apply_off(false);
            s.injection = false;
            s.quad_views = quad_views_there();
            if (const xr_apps::XrApp* app = foreground_xr()) show_xr(s, *app, s.quad_views);
            return s;
        }
        std::optional<State> setup;
        if (!tool_complete) {
            setup = State::ToolMissing;
        } else if (!cached(system_cache, deps.system_check_s, [&, &dir = tool] { return deps.system_files_ok(dir); })) {
            setup = State::NeedsSystemFiles;
        }
        if (setup) {
            s.steamvr = companion_for_panel();
            apply_off(false);
            // OpenXR games need none of PimaxMagic4All: show them anyway
            if (const xr_apps::XrApp* app = foreground_xr()) {
                show_xr(s, *app, quad_views_there());
                s.setup_needed = true;
            } else {
                s.state = *setup;
            }
            return s;
        }

        // Checked without a game too, so Set up can add it before the first OpenXR game
        s.quad_views = quad_views_there();
        s.steamvr = steamvr_runs();
        ensure_companion(s.steamvr);
        const Scene in_front = s.steamvr ? scene : Scene();
        if (!is_game_key(in_front.key)) {
            apply_off(false);
            if (const xr_apps::XrApp* app = foreground_xr()) {  // on another runtime (VDXR, WMR...)
                show_xr(s, *app, s.quad_views);
                return s;
            }
            // With another OpenXR runtime active, the next game may never touch SteamVR
            const bool ready = s.steamvr || cached(other_runtime_cache, deps.system_check_s, deps.other_runtime);
            s.state = ready ? State::NoGame : State::SteamVrOff;
            return s;
        }
        evaluate_game(s, in_front, tool);
        return s;
    }

    void evaluate_game(Status& s, const Scene& in_front, const fs::path& tool) {
        const GameSettings choice = game_settings(in_front.key);
        follow(in_front);
        s.state = State::Off;
        s.game_key = in_front.key;
        s.game_name = !in_front.name.empty() ? in_front.name : !choice.name.empty() ? choice.name : in_front.key;
        s.enabled = choice.enabled;
        s.mode = choice.mode;
        s.invert_y = choice.invert_y;
        s.method_choice = choice.method;
        if (!game.blocked) game.blocked = anti_cheat_reason(in_front.key, in_front.exe);

        bool active = false;
        std::string reason;
        if (!game.blocked->empty()) {
            s.method = Method::None;
            s.state = State::Blocked;
            s.detail = *game.blocked;
        } else if (std::tie(s.method, reason) = method_of(in_front, choice); s.method == Method::Native) {
            s.state = State::Native;
        } else if (s.method == Method::OpenXr) {
            if (const xr_apps::XrApp* app = xr_apps::for_pid(xr_list(), game.pid)) {
                s.runtime = app->runtime;
                s.state = xr_state(*app, s.quad_views, xr_gaze(), in_front.key, driver_feeds(*app));
            } else {
                s.state = s.quad_views ? State::OpenXr : State::NeedsQuadViews;
            }
        } else if (s.method == Method::None) {
            s.state = reason.empty() ? State::Disabled : State::Renderer;
            s.detail = reason;
        } else if (cached(dfr_ui_cache, deps.process_check_s, deps.dfr_ui_running)) {
            s.state = State::DfrUiRunning;
        } else if (choice.enabled && choice.automatic && !anti_cheat_looked_up(in_front.exe)) {
            s.enabled = false;  // turning on by itself needs the anti-cheat check to have really looked
        } else if (choice.enabled) {
            s.state = attach_state(tool, choice, s.game_name);
            // Kept unless MagicAttach itself could not start: the DLLs may load late
            active = s.state == State::Attached || s.state == State::Attaching || s.state == State::Idle ||
                     (s.state == State::AttachFailed && !game.launch_failed);
        }
        if (active) {
            apply_settings(choice);
            if (s.state == State::Attached) s.tracking = read_tracking();
        } else {
            apply_off(true);
        }
    }

    void follow(const Scene& in_front) {
        if (game.pid == in_front.pid && game.exe == in_front.exe) return;
        game = {};
        game.pid = in_front.pid;
        game.exe = in_front.exe;
        game.first_seen = deps.clock();
        // The process id was taken over by another game
        if (const auto found = launched.find(game.pid); found != launched.end() && found->second != game.exe) launched.erase(found);
    }

    bool anti_cheat_looked_up(const std::string& exe) {
        if (checked_exe != exe) anti_cheat_cache.drop();
        checked_exe = exe;
        return cached(anti_cheat_cache, deps.system_check_s, [&] { return anti_cheat_checked(exe); });
    }

    // The user's choice, else what the game looks like
    std::pair<Method, std::string> method_of(const Scene& in_front, const GameSettings& choice) {
        if (choice.method != Method::Auto) return {choice.method, ""};
        if (xr_apps::for_pid(xr_list(), game.pid)) return {Method::OpenXr, ""};  // the layer is in it: certain, unlike its modules
        if (!game.method || deps.clock() - game.first_seen < deps.method_settle_s) {
            std::tie(game.method, game.method_reason) =
                detect_method(in_front.key, in_front.exe, [&](std::string_view dll) { return loaded(dll); });
        }
        return {*game.method, game.method_reason};
    }

    // Brings an enabled game to "DLLs loaded and in use", one step per tick
    State attach_state(const fs::path& tool, const GameSettings& choice, const std::string& name) {
        const double now = deps.clock();
        std::optional<bool> there;
        if (!game.injected) {
            there = has_module();
            game.injected = there == true;
        }
        if (game.injected) {
            if (!game.active) game.active = loaded(kActiveModule).value_or(true);  // can't look: trust it
            if (game.active) return State::Attached;
            if (!game.injected_at) game.injected_at = now;
            return now - *game.injected_at < deps.attach_confirm_s ? State::Attaching : State::Idle;
        }
        if (game.launch_failed) return State::AttachFailed;
        if (!game.launched_at && !launched.count(game.pid)) {
            if (!deps.gaze_ready()) return State::GazeOff;
            apply_settings(choice);  // first: the injected code reads them as it loads
            if (!deps.attach(tool, game.pid)) {
                game.launch_failed = true;
                return State::AttachFailed;
            }
            game.launched_at = now;
            launched[game.pid] = game.exe;
            logger.info("DFR: attaching to {} (pid {})", name, game.pid);
            return State::Attaching;
        }
        if (!there) return State::Attached;  // can't look inside this process: MagicAttach ran, trust it
        return game.launched_at && now - *game.launched_at < deps.attach_confirm_s ? State::Attaching : State::AttachFailed;
    }

    std::string read_tracking() {
        const double now = deps.clock();
        if (game.tracking.empty() && now >= game.next_log_read) {
            game.next_log_read = now + deps.log_read_s;
            game.tracking = deps.tracking(game.exe);
        }
        return game.tracking;
    }

    ConfigStore& config;
    const DfrDeps deps;

    mutable std::mutex view_mutex;  // the three below; held for a moment only
    Status status;
    Scene scene;  // written under tick_mutex too
    PanelActions actions;

    std::mutex queue_mutex;  // the four below
    std::condition_variable wake;
    std::deque<std::pair<uint64_t, Json>> messages;
    uint64_t generation = 0;
    std::thread thread;

    std::atomic<bool> stopping{false};
    std::atomic<bool> scene_wanted{false};

    std::timed_mutex tick_mutex;  // everything below
    std::unique_ptr<Companion> companion;
    bool companion_wanted = false;
    uint64_t sent_connection = 0;
    dashboard::PanelState sent;
    int written_mode = kModeOff;  // what this run last put into the registry
    Game game;
    std::map<int, std::string> launched;  // pid and exe MagicAttach was started for, for games whose modules can't be read
    bool modules_read = false;
    std::optional<Modules> modules_now;
    Cached<std::pair<fs::path, bool>> tool_cache;
    Cached<bool> steamvr_cache, steamvr_installed_cache, system_cache, quad_views_cache, xr_gaze_cache, driver_cache, dfr_ui_cache,
        other_runtime_cache, anti_cheat_cache;
    std::string checked_exe;  // of anti_cheat_cache
    Cached<std::vector<xr_apps::XrApp>> xr_cache;
};

DfrController::DfrController(ConfigStore& config, DfrDeps deps) : impl_(std::make_shared<Impl>(config, std::move(deps))) {}

DfrController::~DfrController() {
    stop();
    if (impl_->thread.joinable()) impl_->thread.join();
}

void DfrController::start() {
    if (impl_->thread.joinable() || impl_->stopping) return;
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
}

void DfrController::stop() {
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->stopping = true;
    }
    impl_->wake.notify_all();
    std::unique_lock lock(impl_->tick_mutex, std::chrono::seconds(1));
    if (!lock) {
        logger.warning("DFR: a check hangs; it finishes on its own thread");
        return;
    }
    impl_->finish();
}

Status DfrController::status() const { return impl_->current_status(); }

std::string DfrController::running_game() const {
    std::lock_guard lock(impl_->view_mutex);
    const Scene& scene = impl_->scene;
    if (is_game_key(scene.key)) return scene.name.empty() ? scene.key : scene.name;
    const Status& status = impl_->status;
    return status.game_name.empty() ? status.game_key : status.game_name;
}

fs::path DfrController::tool_dir() const { return impl_->tool_dir(); }
bool DfrController::auto_enable() const { return impl_->config.get()->settings.gui_dfr_auto_enable; }
DfrController::GameSettings DfrController::game_settings(const std::string& key) const { return impl_->game_settings(key); }
void DfrController::set_game(const std::string& key, const GameChange& change) { impl_->set_game(key, change); }

void DfrController::set_tool_dir(const std::string& path) {
    impl_->config.update({{"gui_dfr_tool_dir", path}}, true);
    recheck_setup();
}

void DfrController::recheck_setup() {
    std::lock_guard lock(impl_->tick_mutex);
    impl_->tool_cache.drop();
    impl_->system_cache.drop();
    impl_->quad_views_cache.drop();
    impl_->steamvr_installed_cache.drop();
    impl_->tick_locked();
}

void DfrController::retry_attach() {
    std::lock_guard lock(impl_->tick_mutex);
    impl_->launched.erase(impl_->game.pid);
    impl_->game.launched_at.reset();
    impl_->game.launch_failed = false;
    impl_->tick_locked();
}

Status DfrController::tick() { return impl_->tick(); }
void DfrController::set_scene_wanted(bool wanted) { impl_->scene_wanted = wanted; }

void DfrController::set_panel_actions(PanelActions actions) {
    std::lock_guard lock(impl_->view_mutex);
    impl_->actions = std::move(actions);
}

dashboard::PanelState DfrController::panel_state(const Status& status) const { return impl_->panel_state(status); }
void DfrController::on_monitor_message(const Json& message) { impl_->on_message(message, std::nullopt); }

}  // namespace etvr
