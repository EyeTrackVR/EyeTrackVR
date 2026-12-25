// Foveated rendering per game: turns PimaxMagic4All on in SteamVR games (Windows), and tells what OpenXR games do with the
// gaze (ovr/dfr.py)
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"
#include "core/ui_thread.hpp"
#include "core/version.hpp"
#include "platform/process.hpp"
#include "platform/registry.hpp"
#include "vr/vr_dashboard.hpp"
#include "vr/xr_apps.hpp"

namespace etvr {
namespace dfr {

// ---- Constants

inline constexpr int kModeOff = 0;
struct Quality {
    const char* name;  // in the settings, and tr("dfr.quality_<name>")
    int value;         // "mode" in the registry
};
inline constexpr Quality kQualities[] = {{"maximum", 1}, {"balanced", 2}, {"minimum", 3}, {"debug", 4}};
inline constexpr const char* kDefaultQuality = "balanced";
// The qualities the user can pick, in order. Release builds leave out "debug", which shows the foveation rings
std::vector<std::string> user_qualities(bool release_build = kReleaseBuild);

// Under HKEY_CURRENT_USER, watched by the injected code: mode, invert_y_axis, ignore_eye_tracking
inline constexpr const char* kRegistryKey = "SOFTWARE\\FR-Utility";

inline constexpr const char* kToolFiles[] = {"MagicAttach_x64.exe", "LibMagicD3D1164.dll", "libPVRClient64.dll", "VarjoLib.dll"};
inline constexpr const char* kSystemFiles[] = {"libPVRClient64.dll", "VarjoLib.dll"};  // also needed in System32

// How a game gets foveated rendering
enum class Method {
    Auto,    // as a setting only: work it out
    Inject,  // PimaxMagic4All, added to the game by this app
    Native,  // the game foveates itself from SteamVR's eye tracking
    OpenXr,  // quad views (Quad-Views-Foveated), or the game's own OpenXR way
    None,    // nothing can, or the user said so
};
const char* method_key(Method method);  // in the settings, and tr("dfr.method_<key>"): "auto", "inject", "native", "openxr", "none"
std::optional<Method> parse_method(std::string_view key);

// Status::tracking when no eye tracker was found: fixed foveation. "": unknown
inline constexpr const char* kTrackingNone = "none";

// ---- Status

enum class State {
    Unsupported,       // nothing works on this machine
    SteamVrOff,
    NoGame,
    ToolMissing,       // no complete PimaxMagic4All copy
    NeedsSystemFiles,
    NeedsQuadViews,    // OpenXR game, and Quad-Views-Foveated is not installed
    DfrUiRunning,      // PimaxMagic4All's own UI would fight us
    Blocked,           // anti-cheat; detail: which
    Off,
    GazeOff,           // on for the game, waiting for EyeTrackVR's gaze output
    Attaching,         // MagicAttach started, the game has not loaded the DLLs yet
    Attached,          // on and in use
    Idle,              // injected, but the game never started using it
    AttachFailed,      // MagicAttach did not start, or the game never loaded the DLLs
    Native,            // built into the game
    OpenXr,            // OpenXR game: quad views, not injection
    Renderer,          // not Direct3D 11, so it can't be injected; detail: the renderer
    Disabled,          // the user set this game's method to None
    // OpenXR games, from the layer's reports
    XrQuadViews,       // Quad-Views-Foveated is reading EyeTrackVR's gaze
    XrQuadViewsNoGaze, // it set up eye tracking, but no gaze is arriving
    XrGameGaze,        // the game reads EyeTrackVR's gaze itself
    XrRuntimeGaze,     // the headset's own eye tracking is in use
    XrDriverGaze,      // SteamVR's eye tracking, which EyeTrackVR's SteamVR driver feeds
    XrRestart,         // started while gaze was off; it won't look again until restarted
    XrNoEyeTracking,   // not reading EyeTrackVR's gaze, as far as the layer sees
};
inline constexpr int kStateCount = static_cast<int>(State::XrNoEyeTracking) + 1;
const char* state_key(State state);  // of tr("dfr.state_<key>"): "needs_system_files", "xr_quad_views_no_gaze"

bool is_setup_state(State state);     // Unsupported, ToolMissing, NeedsSystemFiles: no game is looked at yet
bool can_set_up(State state);         // Set up has something to install
bool has_no_switch(State state);      // the game is handled another way, or not at all
bool is_switchable(State state);      // a game is in front and its switch can be used

struct Status {
    State state = State::NoGame;
    std::string game_key;  // SteamVR app key, "pid.<n>" or "openxr:<exe>"; "" without a game
    std::string game_name;
    bool enabled = false;
    std::string mode = kDefaultQuality;
    std::string detail;
    bool steamvr = false;  // running
    bool invert_y = false;
    std::string tracking;                  // the eye tracker the game uses, kTrackingNone, or "" when unknown
    Method method = Method::Inject;        // in use for this game
    Method method_choice = Method::Auto;   // the saved setting
    bool quad_views = true;                // Quad-Views-Foveated is installed. False: Set up still has it to add
    bool xr_only = false;                  // an OpenXR game outside SteamVR's view: no per-game settings
    bool setup_needed = false;             // PimaxMagic4All isn't set up (beside an OpenXR game's state)
    std::string runtime;                   // of an OpenXR game
    bool injection = true;                 // PimaxMagic4All applies here (Windows with SteamVR installed)
};
// The one-line explanation in the user's language
std::string status_text(const Status& status);

// ---- Checks. Any thread; they read files or processes but keep no state

// Whether a SteamVR app key is a game: not SteamVR's own scenes and tools, nor this app
bool is_game_key(std::string_view key);
// A game known to render quad views when they are offered. exe: a Windows path or "", app_name: the OpenXR app's name
bool is_quad_views_game(std::string_view key = "", std::string_view exe = "", std::string_view app_name = "");
// The detected method, and the renderer when that is what rules injection out. loaded: whether the game has a DLL (lower-case
// name) loaded, nullopt when that can't be told
using ModuleLoaded = std::function<std::optional<bool>(std::string_view dll)>;
std::pair<Method, std::string> detect_method(std::string_view key, std::string_view exe, const ModuleLoaded& loaded);
// What a layer report says about an OpenXR game. driver_gaze: SteamVR's eye tracking there is EyeTrackVR's
State xr_state(const xr_apps::XrApp& app, bool quad_views, bool gaze_ready, std::string_view key = "", bool driver_gaze = false,
               int64_t now_ms = xr_apps::unix_ms());

// Why a game must never be injected (its anti-cheat's name), or "". exe: UTF-8 path or ""
std::string anti_cheat_reason(const std::string& key, const std::string& exe);
// Whether that could really look: the game's folder can be listed
bool anti_cheat_checked(const std::string& exe);

// Where a PimaxMagic4All copy is found without the user choosing a folder
std::vector<paths::fs::path> default_tool_dirs();
// All of them for an empty or missing folder
std::vector<std::string> tool_missing_files(const paths::fs::path& tool_dir);
paths::fs::path system32_dir();
// The system files in System32 are the same as this copy's. Reads them only when they changed since the last call
bool system_files_installed(const paths::fs::path& tool_dir, const paths::fs::path& system32 = system32_dir());
bool system_files_present(const paths::fs::path& system32 = system32_dir());  // of any version
// The cmd.exe command that copies the system files. Throws std::invalid_argument for a path with a character it would act on
std::string system_files_copy(const paths::fs::path& tool_dir, const paths::fs::path& system32 = system32_dir());
// cmd.exe arguments that run each command in turn, whether or not the one before failed
std::string cmd_arguments(const std::vector<std::string>& commands);

// EyeTrackVR's foveation gaze sender is up. False off Windows
bool gaze_output_ready();
paths::fs::path tool_log_path();
// The eye tracker the injected code chose in this game (as Status::tracking), from PimaxMagic4All's log
std::string tracking_from_log(const std::string& exe, const paths::fs::path& log = tool_log_path());

// ---- The companion process, seen from the app

// All methods are quick and called by one thread at a time, unless they say otherwise
class Companion {
public:
    // One message of dfr_monitor.hpp. Runs on the reader thread, must only store it. {"type": "scene", "pid": 0} follows when
    // the connection ends by itself
    using OnMessage = std::function<void(Json message)>;

    virtual ~Companion() = default;  // stop()
    // True starts it unless it runs, at most every 5 s. False ends it and waits, up to about 2 s before it is killed;
    // on_message is not called again after that
    virtual void ensure(bool wanted) = 0;
    // App exit: closes the connection, upon which the companion ends by itself. Doesn't wait for it. Idempotent
    virtual void stop() = 0;
    // 0 while there is none, and a new number for each connection
    virtual uint64_t connection() const = 0;
    // False when there is no connection or it just ended
    virtual bool send(const Json& message) = 0;
};
using CompanionFactory = std::function<std::unique_ptr<Companion>(Companion::OnMessage on_message)>;

// The real one: listens on a free loopback port and spawns process::self_command({"--dfr-monitor", port})
std::unique_ptr<Companion> make_companion(Companion::OnMessage on_message, process::Spawner spawner = process::spawn);

}  // namespace dfr

// What the controller sees of the PC. Empty members are the real checks. They run on the controller's thread, or on one that
// calls tick() or a method that does, never two at once
struct DfrDeps {
    DfrDeps();  // registry: system_registry() on Windows, nullptr elsewhere
    Registry* registry;  // nullptr: no injection on this OS. Must outlive the controller
    dfr::CompanionFactory companion;                                        // dfr::make_companion
    std::function<bool(const paths::fs::path& tool_dir, int pid)> attach;   // starts MagicAttach; false when it can't
    std::function<bool()> supported;                                        // foveation_support::supported
    std::function<bool()> steamvr_installed;                                // foveation_support::steamvr_installed
    std::function<bool()> steamvr_running;                                  // vrserver_running
    std::function<bool()> dfr_ui_running;
    std::function<bool()> other_runtime;                                    // an OpenXR runtime other than SteamVR's is active
    std::function<bool()> driver_registered;                                // EyeTrackVR's, with SteamVR
    std::function<bool()> quad_views_installed;                             // quad_views::installed
    std::function<bool(const paths::fs::path& tool_dir)> system_files_ok;   // dfr::system_files_installed
    std::function<bool()> gaze_ready;                                       // dfr::gaze_output_ready
    std::function<bool()> xr_gaze_ready;                                    // the gaze shared memory is there
    std::function<std::optional<std::set<std::string>>(int pid)> modules;   // process::modules_of
    std::function<std::string(const std::string& exe)> tracking;            // dfr::tracking_from_log
    std::function<std::vector<xr_apps::XrApp>()> xr_apps;                   // xr_apps::read_apps
    std::function<void(std::function<void()>)> run_on_ui = ui_thread::post;
    std::function<double()> clock = now_s;
    bool release_build = kReleaseBuild;

    // Seconds
    double tick_s = 0.5;
    double process_check_s = 2.0;    // process lists
    double tool_check_s = 2.0;
    double xr_check_s = 1.0;
    double system_check_s = 5.0;     // System32, registry, installed programs
    double attach_confirm_s = 15.0;  // from MagicAttach to the DLLs showing up in the game
    double method_settle_s = 10.0;   // a game loads its renderer and VR runtime within this
    double log_read_s = 1.0;
};

// One per app. Follows the game in front, applies its saved choice, and feeds the dashboard panel. Runs on its own thread;
// messages of the companion process are handled there too.
// Methods are thread-safe. Those marked (ticks) re-evaluate before returning: usually a few ms, up to about 2 s when that ends
// the companion process
class DfrController {
public:
    // config must outlive it
    explicit DfrController(ConfigStore& config, DfrDeps deps = {});
    ~DfrController();  // stop()
    DfrController(const DfrController&) = delete;
    DfrController& operator=(const DfrController&) = delete;

    void start();
    // App exit: turns foveated rendering off in a running game and lets the companion go. Waits up to 1 s for a tick to end.
    // Idempotent; tick() does nothing afterwards
    void stop();

    // The result of the last tick; never waits for one
    dfr::Status status() const;
    // The VR game running now, by name, or "". Never waits
    std::string running_game() const;

    // The chosen PimaxMagic4All folder, or the first complete one in a default place, or ""
    paths::fs::path tool_dir() const;
    bool auto_enable() const;
    struct GameSettings {
        bool enabled = false;
        bool automatic = false;  // no saved switch: follows "turn on automatically"
        std::string mode = dfr::kDefaultQuality;
        bool invert_y = false;
        dfr::Method method = dfr::Method::Auto;
        std::string name;
    };
    GameSettings game_settings(const std::string& key) const;

    struct GameChange {  // only what is set changes
        std::optional<bool> enabled;
        std::optional<std::string> mode;  // ignored when not in user_qualities()
        std::optional<bool> invert_y;
        std::optional<dfr::Method> method;
    };
    // Saves this game's choice in gui_dfr_games. Ignored for a key that is no game. Listeners of the ConfigStore run here (ticks)
    void set_game(const std::string& key, const GameChange& change);
    void set_tool_dir(const std::string& path);  // UTF-8, "": the default places. Saved (ticks)
    void recheck_setup();                        // the tool folder, System32 or Quad-Views-Foveated changed (ticks)
    void retry_attach();                         // runs MagicAttach again for the game in front (ticks)
    dfr::Status tick();

    // Background mode needs the running game even with the dashboard off
    void set_scene_wanted(bool wanted);

    // The panel's buttons, run through run_on_ui; empty ones do nothing
    struct PanelActions {
        std::function<void()> recalibrate, recenter, refine;
        // {the expression refinement can run, one is stored}. Called during a tick on any thread: quick and thread-safe
        std::function<std::pair<bool, bool>()> refine_state;
    };
    void set_panel_actions(PanelActions actions);
    // What the panel shows for a status, in the user's language
    dashboard::PanelState panel_state(const dfr::Status& status) const;

    // Handles one message of the companion on the calling thread (ticks for "scene"). For tests; messages of the real one
    // come in by themselves
    void on_monitor_message(const Json& message);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;  // shared with panel actions that wait for the UI thread
};

}  // namespace etvr
