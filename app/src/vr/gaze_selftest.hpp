// "Check VR eye gaze": tests the way of the gaze into foveated rendering link by link (ovr/gaze_selftest.py).
// Texts are English only
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"
#include "osc/foveation_gaze_sender.hpp"
#include "osc/gaze_shared_memory.hpp"
#include "platform/process.hpp"
#include "vr/xr_apps.hpp"
#include "vr/xr_runtime.hpp"

namespace etvr {

class OpenVrSession;
class SharedMemory;

// The newest gaze sample, for one thread that reads it often. Opens the block again when EyeTrackVR restarts
class GazeBlockReader {
public:
    static constexpr double kReopenS = 1.0;
    static constexpr double kStaleS = 1.0;

    explicit GazeBlockReader(std::string memory_name = gaze_shm::kName, std::string mutex_name = kFoveationMutex,
                             std::function<double()> clock = now_s);
    ~GazeBlockReader();
    // Never blocks. nullopt without a publisher or a consistent sample
    std::optional<gaze_shm::GazeSample> read();
    void close();

private:
    std::string memory_name_, mutex_name_;
    std::function<double()> clock_;
    std::unique_ptr<SharedMemory> memory_;
    double next_open_ = 0;
    std::optional<uint32_t> count_;
    std::optional<double> stale_since_;
};

namespace gaze_selftest {

inline constexpr const char* kArgument = "--gaze-selftest";
inline constexpr const char* kProbeArgument = "--gaze-selftest-probe";
inline constexpr const char* kReportName = "gaze_selftest.txt";
inline constexpr double kFreshS = 1.0;
inline constexpr double kProbeTimeoutS = 20.0;
inline constexpr size_t kLogTailBytes = 2 * 1024 * 1024;

// The process with kArgument: prints the report, saves it beside the logs, returns 0 if nothing failed, else 1
int report_main();
// The process with kProbeArgument [file]: writes openvr_probe_payload() as one JSON line to stdout and the file. Returns 0
int probe_main(const std::string& out_file = "");

enum class Result { Pass, Fail, Warn, Skip };
struct Check {
    std::string id;
    std::string title;
    Result status = Result::Pass;
    std::string message;
    std::string detail;
    std::string hint;  // what to do when this is the first failure or warning
};

// ---- What the probes find

struct GazeBlock {
    bool exists = false;
    std::optional<gaze_shm::GazeSample> sample;
    std::string where;
};
struct DriverState {
    paths::fs::path expected_dir;
    std::string binary_relpath;
    bool has_manifest = false;
    bool has_binary = false;
    std::optional<paths::fs::path> paths_file;           // openvrpaths.vrpath
    std::optional<std::vector<std::string>> registered;  // EyeTrackVR's entries; nullopt: the file is unreadable
    std::string steamvr_setting;                         // "disabled" or "blocked_by_safe_mode" in steamvr.vrsettings, else ""
};
struct LayerState {
    paths::fs::path expected_dir;
    bool bundled = false;
    bool installed = false;
    std::vector<std::string> entries;
};
struct LogTail {
    std::optional<paths::fs::path> path;
    std::string text;
    std::vector<std::string> searched;
};

// ---- The real probes. They change nothing

GazeBlock read_gaze_block(const std::string& memory_name = gaze_shm::kName);  // blocks up to 0.1 s for a consistent sample
DriverState driver_state();
DriverState driver_state(const paths::fs::path& expected_dir, const std::optional<paths::fs::path>& paths_file);
LayerState layer_state();
// The end of SteamVR's vrserver.txt, found through openvrpaths.vrpath or in these Steam folders
LogTail find_vrserver_log();
LogTail find_vrserver_log(const std::optional<paths::fs::path>& paths_file, const std::vector<paths::fs::path>& steam_dirs);
// Whole lines within the last max_bytes. Throws std::filesystem::filesystem_error
std::string read_tail(const paths::fs::path& file, size_t max_bytes = kLogTailBytes);
// openvr_probe_payload() of a child process of this app, or {"ok": false, "error": ...}. Blocks up to timeout_s
Json run_openvr_probe(double timeout_s = kProbeTimeoutS, const process::Runner& run = process::run);
// What an OpenVR app sees on the headset: ok, error, interface, hmd_connected, tracking_system, model, manufacturer,
// runtime_version, prop {value, code, error}, foveation {available, where, samples, errors}. open empty: open_openvr
Json openvr_probe_payload(const std::function<std::unique_ptr<OpenVrSession>()>& open = {});

// Empty members are the functions above and the checks the app itself uses
struct Probes {
    std::function<bool()> supported;                                   // foveation_support::supported
    std::function<GazeBlock()> read_gaze;
    std::function<int64_t()> now_ns;
    std::function<std::optional<uint32_t>()> clock_id;                 // gaze_shm::clock_id
    std::function<std::optional<bool>()> mutex_exists;                 // NamedMutex::exists(kFoveationMutex)
    std::function<DriverState()> driver_state;
    std::function<LayerState()> layer_state;
    std::function<bool()> eac_running;
    std::function<bool()> steamvr_running;
    std::function<LogTail()> vrserver_log;
    std::function<Json()> openvr_probe;                                // called at most once per run_checks()
    std::function<std::optional<xr_runtime::Runtime>()> xr_runtime;
    std::function<std::vector<xr_apps::XrApp>()> xr_apps;
    std::function<std::optional<bool>()> quad_views;                   // nullopt: not Windows
    std::optional<bool> from_source;                                   // hints then say how to build; nullopt: paths::source_root()
};

// ---- vrserver.txt

struct LogFindings {
    bool session_found = false;
    bool loaded = false;
    bool driver_started = false;
    bool disabled = false;  // in SteamVR's settings
    std::optional<bool> shim;
    bool shim_patch_failed = false;
    std::optional<std::string> wrapped_serial;
    std::string attach_route;  // "shim" or "direct"
    int attach_device = 0;
    std::optional<std::string> attach_error;  // "None" when it worked; nullopt: never attached
    int attach_code = 0;
    std::optional<std::string> update_error;  // "InvalidHandle (3)"
    std::optional<int> prop_value;
    int prop_code = 0;
    std::vector<std::string> driver_lines;
    std::vector<std::string> steamvr_lines;
};
// Of the last SteamVR session in the text
LogFindings parse_vrserver_log(std::string_view text);

// ---- Checks

Check check_setting(const Settings& settings);
Check check_publisher(const Probes& probes);
Check check_mutex(const Probes& probes);
// openxr_only: the runtime's name on a PC without SteamVR, else ""
Check check_driver(const Probes& probes, const std::string& openxr_only = "");
Check check_layer(const Probes& probes, const std::string& openxr_only = "");
Check check_vrserver_log(const Probes& probes, bool steamvr_running);
Check check_openvr_hmd(const Json& probe);
Check check_openvr_foveation(const Json& probe);

// All checks in order; one whose prerequisite failed is skipped, one that throws counts as failed.
// Blocks, up to kProbeTimeoutS and a little
std::vector<Check> run_checks(const Settings& settings, const Probes& probes = {});
// What to do about the first failure or warning
std::string next_steps(const std::vector<Check>& checks);
// when: "2026-11-14 10:10:00"; "": now
std::string format_report(const std::vector<Check>& checks, const std::string& when = "");

}  // namespace gaze_selftest
}  // namespace etvr
