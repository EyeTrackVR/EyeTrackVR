#include "vr/gaze_selftest.hpp"

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "core/log.hpp"
#include "platform/bundle_paths.hpp"
#include "platform/named_mutex.hpp"
#include "platform/os.hpp"
#include "vr/anticheat_guard.hpp"
#include "vr/dfr.hpp"
#include "vr/foveation_support.hpp"
#include "vr/openvr_service.hpp"
#include "vr/path_text.hpp"
#include "vr/quad_views.hpp"
#include "vr/steamvr_driver_registration.hpp"

namespace etvr::gaze_selftest {
namespace {

namespace fs = std::filesystem;
using path_text::native_text;

constexpr const char* kDriver = steamvr_driver::kDriverName;

// The real checks where the caller gave none
Probes complete(Probes p) {
    if (!p.supported) p.supported = foveation_support::supported;
    if (!p.read_gaze) p.read_gaze = [] { return read_gaze_block(); };
    if (!p.now_ns) p.now_ns = now_ns;
    if (!p.clock_id) p.clock_id = gaze_shm::clock_id;
    if (!p.mutex_exists) p.mutex_exists = [] { return NamedMutex::exists(kFoveationMutex); };
    if (!p.driver_state) p.driver_state = [] { return driver_state(); };
    if (!p.layer_state) p.layer_state = layer_state;
    if (!p.eac_running) p.eac_running = eac_running;
    if (!p.steamvr_running) p.steamvr_running = vrserver_running;
    if (!p.vrserver_log) p.vrserver_log = [] { return find_vrserver_log(); };
    if (!p.openvr_probe) p.openvr_probe = [] { return run_openvr_probe(); };
    if (!p.xr_runtime) p.xr_runtime = [] { return xr_runtime::active_runtime(); };
    if (!p.xr_apps) p.xr_apps = [] { return xr_apps::read_apps(); };
    if (!p.quad_views) p.quad_views = [] { return os::kIsWindows ? std::optional(quad_views::installed()) : std::nullopt; };
    if (!p.from_source) p.from_source = !paths::source_root().empty();
    return p;
}

const char* label(Result status) {
    switch (status) {
        case Result::Pass: return "PASS";
        case Result::Fail: return "FAIL";
        case Result::Warn: return "WARN";
        case Result::Skip: return "SKIP";
    }
    return "";
}

std::string flags_text(uint32_t flags) {
    std::string names;
    if (flags & gaze_shm::kFlagGazeValid) names = "gaze";
    if (flags & gaze_shm::kFlagOpennessValid) names += names.empty() ? "openness" : "+openness";
    return names.empty() ? "none" : names;
}

std::string joined(const std::vector<std::string>& texts, const char* separator) {
    return fmt::format("{}", fmt::join(texts, separator));
}

std::string build_hint(const Probes& p, const char* folder) {
    if (!*p.from_source) return "Reinstall EyeTrackVR.";
    return fmt::format("Build it: cmake -S native/{0} -B build/{0} && cmake --build build/{0} --config Release, then restart EyeTrackVR.", folder);
}

// The active runtime's name on a PC without SteamVR (VDXR, Meta, WMR, Monado, WiVRn...), else ""
std::string openxr_only_runtime(const Probes& p) {
    try {
        if (p.driver_state().paths_file) return "";
        const auto runtime = p.xr_runtime();
        return runtime && runtime->exists && runtime->kind != xr_runtime::Kind::SteamVr ? runtime->name : "";
    } catch (const std::exception&) {
        return "";
    }
}

Check check_steamvr_running(const Probes& p, const std::string& openxr_only) {
    Check check{"steamvr", "SteamVR running", Result::Pass, "vrserver is running", "", ""};
    if (!openxr_only.empty()) {
        check.status = Result::Skip;
        check.message = fmt::format("SteamVR is not installed; {} is the runtime", openxr_only);
    } else if (!p.steamvr_running()) {
        check.status = Result::Fail;
        check.message = "SteamVR is not running";
        check.hint =
            "Start SteamVR with the headset connected and wait until the headset shows as ready, keep EyeTrackVR tracking, then run this "
            "check again. The remaining checks need a running SteamVR.";
    }
    return check;
}

Check check_xr_runtime(const Probes& p) {
    Check check{"openxr_runtime", "OpenXR runtime", Result::Skip, "no active OpenXR runtime", "", ""};
    const auto runtime = p.xr_runtime();
    if (!runtime) {
        check.hint = "Only OpenXR games need one. Set one active in your VR software (SteamVR, Virtual Desktop, Monado, WiVRn...).";
        return check;
    }
    check.detail = runtime->manifest;
    if (!runtime->exists) {
        check.status = Result::Warn;
        check.message = runtime->name + ": its manifest is missing";
        check.hint = "Reinstall or re-select your OpenXR runtime; OpenXR games can't start without it.";
        return check;
    }
    check.status = Result::Pass;
    check.message = fmt::format("{}: gaze reaches OpenXR games through EyeTrackVR's {}", runtime->name,
                                runtime->kind == xr_runtime::Kind::SteamVr ? "SteamVR driver" : "OpenXR layer");
    return check;
}

Check check_quad_views(const Probes& p) {
    const char* const title = "Quad-Views-Foveated";
    const std::optional<bool> installed = p.quad_views();
    if (!installed) return {"quad_views", title, Result::Skip, "Windows only", "", ""};
    if (*installed) return {"quad_views", title, Result::Pass, "installed: quad views games follow your eyes", "", ""};
    return {"quad_views",
            title,
            Result::Warn,
            "not installed or switched off: quad views games (DCS World, Pavlov VR...) get no eye-tracked foveation",
            "",
            "Press Set up under Foveated rendering in EyeTrackVR's settings."};
}

std::pair<Result, const char*> xr_text(dfr::State state) {
    switch (state) {
        case dfr::State::XrQuadViews: return {Result::Pass, "quad views, following your eyes (Quad-Views-Foveated reads gaze)"};
        case dfr::State::XrQuadViewsNoGaze: return {Result::Warn, "Quad-Views-Foveated is set up, but no gaze is arriving"};
        case dfr::State::XrGameGaze: return {Result::Pass, "the game reads EyeTrackVR's gaze itself"};
        case dfr::State::XrRuntimeGaze: return {Result::Pass, "uses the headset's own eye tracking (from the runtime)"};
        case dfr::State::XrDriverGaze: return {Result::Pass, "reads EyeTrackVR's gaze from SteamVR (EyeTrackVR's SteamVR driver)"};
        case dfr::State::XrRestart: return {Result::Warn, "started before gaze was on: restart the game"};
        case dfr::State::XrNoEyeTracking: return {Result::Pass, "isn't reading EyeTrackVR's gaze"};
        case dfr::State::NeedsQuadViews: return {Result::Warn, "quad views game, but Quad-Views-Foveated is not installed"};
        default: return {Result::Pass, dfr::state_key(state)};
    }
}

Check check_xr_apps(const Probes& p, bool gaze_ready, bool driver_ok) {
    Check check{"openxr_apps", "OpenXR games", Result::Skip, "no OpenXR game is running", "", ""};
    const std::vector<xr_apps::XrApp> apps = p.xr_apps();
    if (apps.empty()) {
        check.hint = "Start an OpenXR game, then run this check again to see what it gets.";
        return check;
    }
    check.status = Result::Pass;
    const bool quad_views = p.quad_views().value_or(true);
    std::vector<std::string> rows;
    for (const xr_apps::XrApp& app : apps) {
        // SteamVR's eye tracking is EyeTrackVR's while its driver is registered there
        const bool driver_gaze =
            driver_ok && app.gaze_source == xr_apps::kGazeRuntime && xr_runtime::kind_of(app.runtime) == xr_runtime::Kind::SteamVr;
        const auto [status, text] = xr_text(dfr::xr_state(app, quad_views, gaze_ready, "", driver_gaze));
        if (status == Result::Warn) check.status = Result::Warn;
        std::vector<std::string> where;
        for (const std::string* part : {&app.runtime, &app.system, &app.graphics}) {
            if (!part->empty()) where.push_back(*part);
        }
        rows.push_back(fmt::format("{} (pid {}; {}): {}, gaze reads: QVF {}, game {}", app.name(), app.pid, joined(where, ", "), text,
                                   app.qvf_gaze_reads, app.app_gaze_reads));
        if (rows.size() == 1) check.message = app.name() + ": " + text;
    }
    check.detail = joined(rows, "\n");
    if (check.status == Result::Warn) {
        check.hint =
            "Keep EyeTrackVR tracking with \"Foveated rendering support\" on, then restart the game: OpenXR games and Quad-Views-Foveated "
            "check for eye tracking once, when they start.";
    }
    return check;
}

const Check* by_id(const std::vector<Check>& checks, std::string_view id) {
    const auto found = std::find_if(checks.begin(), checks.end(), [&](const Check& check) { return check.id == id; });
    return found == checks.end() ? nullptr : &*found;
}

// As Python writes a value that may be missing
std::string text_of(const Json& data, const char* key) {
    const auto found = data.find(key);
    if (found == data.end() || found->is_null()) return "None";
    return found->is_string() ? found->get<std::string>() : found->dump();
}
bool is_true(const Json& data, const char* key) {
    const auto found = data.find(key);
    return found != data.end() && found->is_boolean() && found->get<bool>();
}
Json part_of(const Json& data, const char* key, Json::value_t type) {
    const auto found = data.find(key);
    return found != data.end() && found->type() == type ? *found : Json(type);
}

std::string now_text() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return fmt::format("{:%Y-%m-%d %H:%M:%S}", local);
}

}  // namespace

Check check_setting(const Settings& settings) {
    if (settings.gui_foveation_gaze) return {"setting", "Setting", Result::Pass, "\"Foveated rendering support\" is on", "", ""};
    return {"setting",
            "Setting",
            Result::Fail,
            "\"Foveated rendering support\" is off, so EyeTrackVR publishes no gaze for VR",
            "",
            "Turn on \"Foveated rendering support\" in EyeTrackVR's settings. That also registers the SteamVR driver and the OpenXR layer. "
            "Then restart SteamVR (it loads drivers only at startup) and run this check again while EyeTrackVR is tracking."};
}

Check check_publisher(const Probes& probes) {
    const Probes p = complete(probes);
    const GazeBlock block = p.read_gaze();
    Check check{"publisher", "Publisher", Result::Fail, "", "", ""};
    if (!block.exists) {
        check.message = fmt::format("no gaze shared memory ({}): EyeTrackVR is not running or has not started publishing", block.where);
        check.hint =
            "Start EyeTrackVR with both cameras streaming and keep it open: the gaze block exists only while EyeTrackVR runs with the "
            "setting on. Run this check from a second window while it tracks.";
        return check;
    }
    if (!block.sample) {
        check.message = fmt::format("gaze shared memory exists ({}) but holds no valid sample (wrong version or corrupt)", block.where);
        check.hint =
            "Close every EyeTrackVR copy and any tool that reads the gaze block, start EyeTrackVR again and rerun this check.";
        return check;
    }
    const gaze_shm::GazeSample& sample = *block.sample;
    check.detail = fmt::format("{}: sample #{} from pid {}", block.where, sample.sample_count, sample.pid);
    constexpr const char* kEyes[] = {"left", "right", "combined"};
    for (size_t i = 0; i < sample.eyes.size(); ++i) {
        const gaze_shm::GazeEye& eye = sample.eyes[i];
        check.detail += fmt::format("\n{}: flags={} openness={:.2f} confidence={:.2f} direction=({:+.3f}, {:+.3f}, {:+.3f})", kEyes[i],
                                    flags_text(eye.flags), eye.openness, eye.confidence, eye.direction[0], eye.direction[1], eye.direction[2]);
    }
    if (sample.clock != p.clock_id()) {
        check.status = Result::Warn;
        check.message = fmt::format("gaze shared memory uses clock {}, not this OS's; can't tell its age", sample.clock);
        return check;
    }
    if (sample.sample_count == 0) {
        check.message = "gaze shared memory exists but nothing was published yet (no tracked frames)";
        check.hint =
            "EyeTrackVR is running but not tracking: check both cameras show a picture and an eye tracking algorithm is on, then run this "
            "check again.";
        return check;
    }
    const double age_s = static_cast<double>(p.now_ns() - sample.publish_time_ns) / 1e9;
    if (age_s > kFreshS || age_s < -kFreshS) {
        check.message = fmt::format("gaze is stale: last sample {:.1f} s old (EyeTrackVR stopped tracking or was closed)", age_s);
        check.hint =
            "EyeTrackVR is not publishing fresh gaze: make sure it is open, both cameras stream and the eyes are tracked, then run this "
            "check again while it tracks.";
        return check;
    }
    if (!(sample.eyes[gaze_shm::kCombined].flags & gaze_shm::kFlagGazeValid)) {
        check.status = Result::Warn;
        check.message = fmt::format("fresh ({:.0f} ms old) but gaze is flagged invalid right now (eyes closed or lost)", age_s * 1000);
        check.hint =
            "Keep your eyes open and in view of the cameras while the check runs; if gaze stays invalid, recalibrate in EyeTrackVR.";
        return check;
    }
    check.status = Result::Pass;
    check.message = fmt::format("fresh ({:.0f} ms old), combined gaze valid", age_s * 1000);
    return check;
}

Check check_mutex(const Probes& probes) {
    const std::optional<bool> exists = complete(probes).mutex_exists();
    const char* const title = "Publisher mutex";
    if (!exists) return {"mutex", title, Result::Skip, "only used on Windows", "", ""};
    if (*exists) return {"mutex", title, Result::Pass, fmt::format("{} is held", kFoveationMutex), "", ""};
    return {"mutex",
            title,
            Result::Warn,
            fmt::format("{} does not exist; PimaxMagic4All won't open its UDP gaze port", kFoveationMutex),
            "",
            "Restart EyeTrackVR. Only PimaxMagic4All's UDP gaze path needs this mutex; the SteamVR and OpenXR checks do not."};
}

Check check_driver(const Probes& probes, const std::string& openxr_only) {
    const Probes p = complete(probes);
    const DriverState s = p.driver_state();
    Check check{"driver", "SteamVR driver", Result::Fail, "", "", ""};
    if (!openxr_only.empty()) {
        check.status = Result::Skip;
        check.message = fmt::format("SteamVR is not installed; {} games use the OpenXR layer", openxr_only);
        return check;
    }
    const std::string expected = native_text(s.expected_dir);
    if (!s.has_manifest || !s.has_binary) {
        std::vector<std::string> missing;
        if (!s.has_manifest) missing.push_back(steamvr_driver::kManifest);
        if (!s.has_binary) missing.push_back(s.binary_relpath);
        check.message = fmt::format("driver not found at {} (missing {})", expected, joined(missing, ", "));
        check.hint = "The SteamVR driver is not on this PC. " + build_hint(p, "steamvr_driver");
        return check;
    }
    if (!s.paths_file) {
        check.message = "SteamVR has never run for this user (no openvrpaths.vrpath)";
        check.hint =
            "Install SteamVR and start it once, close it, restart EyeTrackVR (it registers the driver at startup while the setting is on), "
            "then start SteamVR again.";
        return check;
    }
    if (!s.registered) {
        check.message = "cannot read " + native_text(*s.paths_file);
        check.hint = "SteamVR's openvrpaths.vrpath is unreadable. Start SteamVR once so it rewrites it, then restart EyeTrackVR.";
        return check;
    }
    if (std::none_of(s.registered->begin(), s.registered->end(),
                     [&](const std::string& entry) { return steamvr_driver::same_path(entry, expected); })) {
        const std::string where =
            s.registered->empty() ? "not listed" : "another install's copy is registered: " + joined(*s.registered, ", ");
        check.message = fmt::format("not registered with SteamVR ({} in {})", where, native_text(*s.paths_file));
        check.hint =
            "EyeTrackVR registers its driver while \"Foveated rendering support\" is on: turn the setting off and on again (or restart "
            "EyeTrackVR), then restart SteamVR.";
        return check;
    }
    if (!s.steamvr_setting.empty()) {
        check.message = fmt::format("registered, but {} in SteamVR's settings (driver_{} in steamvr.vrsettings)",
                                    s.steamvr_setting == "blocked_by_safe_mode" ? "blocked by SteamVR safe mode" : "turned off", kDriver);
        check.detail = expected;
        check.hint =
            "SteamVR is set not to load EyeTrackVR's driver. In SteamVR: Settings > Startup / Shutdown > Manage Add-ons, turn EyeTrackVR "
            "on, then restart SteamVR.";
        return check;
    }
    check.status = Result::Pass;
    check.message = "registered: " + expected;
    return check;
}

Check check_layer(const Probes& probes, const std::string& openxr_only) {
    const Probes p = complete(probes);
    const LayerState s = p.layer_state();
    // Without SteamVR it is the only way gaze reaches a game
    Check check{"openxr_layer", "OpenXR layer", openxr_only.empty() ? Result::Warn : Result::Fail, "", "", ""};
    const std::string only = openxr_only.empty()
                                 ? "Only non-SteamVR OpenXR runtimes need it; it does not affect the SteamVR checks."
                                 : fmt::format("It is how gaze reaches games on {}.", openxr_only);
    if (!s.bundled) {
        check.message = "layer not found at " + native_text(s.expected_dir);
        check.hint = build_hint(p, "openxr_layer") + " " + only;
        return check;
    }
    if (s.installed) {
        check.status = Result::Pass;
        check.message = "installed as an implicit layer";
        check.detail = joined(s.entries, "\n");
        return check;
    }
    if (s.entries.empty() && p.eac_running()) {
        check.status = Result::Skip;
        check.message = "switched off while an Easy Anti-Cheat game runs; it comes back when the game closes";
        return check;
    }
    check.message = "not installed for this install";
    if (!s.entries.empty()) check.message += " (registered elsewhere: " + joined(s.entries, ", ") + ")";
    check.hint = "Turn \"Foveated rendering support\" off and on again, or restart EyeTrackVR. " + only;
    return check;
}

Check check_vrserver_log(const Probes& probes, bool steamvr_running) {
    const LogTail tail = complete(probes).vrserver_log();
    Check check{"vrserver_log", "SteamVR log", Result::Fail, "", "", ""};
    if (!tail.path) {
        check.status = Result::Warn;
        check.message = "could not find SteamVR's vrserver.txt";
        check.detail = "looked in:\n" + joined(tail.searched, "\n");
        check.hint =
            "SteamVR's log folder was not found, so the driver's attach result is unknown. Look for \"eyetrackvr:\" lines in "
            "Steam\\logs\\vrserver.txt by hand.";
        return check;
    }
    const LogFindings f = parse_vrserver_log(tail.text);
    const std::string when = steamvr_running ? "current SteamVR session" : "last SteamVR session; SteamVR is not running now";
    const auto add_last = [&](const char* who, const std::vector<std::string>& lines, size_t count) {
        for (size_t i = lines.size() > count ? lines.size() - count : 0; i < lines.size(); ++i) {
            check.detail += fmt::format("\n{}: {}", who, lines[i]);
        }
    };
    check.detail = fmt::format("{} ({})", native_text(*tail.path), when);
    add_last("SteamVR", f.steamvr_lines, 3);
    add_last(kDriver, f.driver_lines, 8);
    if (f.disabled && !f.loaded) {
        check.message = fmt::format("SteamVR skipped the driver: disabled in its settings ({})", when);
        check.hint = "In SteamVR: Settings > Startup / Shutdown > Manage Add-ons, turn EyeTrackVR on, then restart SteamVR.";
        return check;
    }
    if (!f.loaded) {
        check.message = fmt::format("SteamVR did not load the driver ({})", when);
        check.hint = fmt::format(
            "{} SteamVR: SteamVR loads drivers only at startup, so a driver registered while it ran is picked up next time. If it still "
            "isn't loaded, look for EyeTrackVR under SteamVR Settings > Startup / Shutdown > Manage Add-ons.",
            steamvr_running ? "Restart" : "Start");
        return check;
    }
    if (!f.attach_error) {
        check.message = fmt::format("driver loaded but never attached to a headset{} ({})",
                                    f.shim_patch_failed || f.shim == false ? " (and its HMD hook could not be installed)" : "", when);
        check.hint = fmt::format(
            "No headset reached the driver. Connect and power the headset, {} steamvr and wait until it shows as ready, then run this check "
            "again.",
            steamvr_running ? "restart" : "start");
        return check;
    }
    const std::string attach = fmt::format("Attach via {} to device {} -> {} ({})", f.attach_route, f.attach_device, *f.attach_error, f.attach_code);
    if (*f.attach_error == "PermissionDenied") {
        check.message = fmt::format(
            "{}: SteamVR refused a cross-driver component (the headset's driver does not let other drivers add an eye tracking component to "
            "its HMD) ({})",
            attach, when);
        check.hint =
            "SteamVR refused to let EyeTrackVR's driver add eye tracking to this headset (PermissionDenied). Settings on this PC can't "
            "change that. Report the headset model and this output to EyeTrackVR.";
        return check;
    }
    if (*f.attach_error != "None") {
        check.message = fmt::format("{}: SteamVR rejected the eye tracking component ({})", attach, when);
        check.hint = fmt::format("SteamVR rejected the eye tracking component ({}). Report the headset model and this output to EyeTrackVR.",
                                 *f.attach_error);
        return check;
    }
    if (!f.prop_value) {
        check.status = Result::Warn;
        check.message = fmt::format("{}; no Prop_SupportsXrEyeGazeInteraction_Bool line yet ({})", attach, when);
        check.hint =
            "The driver attached but hasn't set the support property yet. Wait a few seconds with EyeTrackVR tracking and run this check "
            "again.";
        return check;
    }
    if (f.prop_code != 0) {
        check.message = fmt::format("{}; setting Prop_SupportsXrEyeGazeInteraction_Bool failed (error {}) ({})", attach, f.prop_code, when);
        check.hint =
            "SteamVR refused the eye gaze support property on this headset. Report the headset model and this output to EyeTrackVR.";
        return check;
    }
    const std::string property = fmt::format("Prop_SupportsXrEyeGazeInteraction_Bool = {}", *f.prop_value);
    if (*f.prop_value != 1) {
        check.status = Result::Warn;
        check.message = fmt::format("{}; {}: the driver saw no gaze published when it last checked ({})", attach, property, when);
        check.hint =
            "The driver attached, but EyeTrackVR wasn't publishing gaze when it last checked. Keep EyeTrackVR tracking with the setting on; "
            "the driver re-checks every second.";
        return check;
    }
    if (f.update_error) {
        check.status = Result::Warn;
        check.message = fmt::format("{}; {}; but UpdateEyeTrackingComponent -> {} ({})", attach, property, *f.update_error, when);
        check.hint = "SteamVR rejects the gaze updates themselves. Report the headset model and this output.";
        return check;
    }
    check.status = Result::Pass;
    check.message = fmt::format("{}; {} ({})", attach, property, when);
    return check;
}

Check check_openvr_hmd(const Json& probe) {
    Check check{"openvr_hmd", "OpenVR HMD", Result::Fail, "", "", ""};
    if (!is_true(probe, "ok")) {
        check.message = "could not open an OpenVR background session: " + text_of(probe, "error");
        check.hint =
            "SteamVR is running but refused a background OpenVR session. Wait until SteamVR has fully started (headset ready) and run this "
            "check again.";
        return check;
    }
    std::vector<std::string> names, details;
    for (const char* key : {"tracking_system", "model"}) {
        if (const std::string text = text_of(probe, key); text != "None" && !text.empty()) names.push_back(text);
    }
    for (const char* key : {"tracking_system", "model", "manufacturer", "runtime_version", "interface"}) {
        details.push_back(fmt::format("{}: {}", key, text_of(probe, key)));
    }
    const std::string hmd = names.empty() ? "unknown" : joined(names, " / ");
    check.detail = joined(details, "\n");
    if (!is_true(probe, "hmd_connected")) {
        check.message = "SteamVR has no headset connected";
        check.hint = "Connect and power the headset and wait until SteamVR shows it as ready, then run this check again.";
        return check;
    }
    const Json property = part_of(probe, "prop", Json::value_t::object);
    if (const auto code = property.find("code"); code != property.end() && code->is_number() && *code != 0) {
        check.message = fmt::format("HMD ({}) has no Prop_SupportsXrEyeGazeInteraction_Bool ({})", hmd, text_of(property, "error"));
        check.hint =
            "Apps can't see eye gaze support on this HMD: the driver never set the property. See the SteamVR log check above for why.";
        return check;
    }
    const bool on = is_true(property, "value");
    check.message = fmt::format("HMD ({}) reports Prop_SupportsXrEyeGazeInteraction_Bool = {}", hmd, on);
    if (on) {
        check.status = Result::Pass;
    } else {
        check.hint =
            "OpenVR apps see no eye gaze support. The driver sets it only while EyeTrackVR publishes fresh gaze (checked once a second): "
            "fix the first failing check above, or keep EyeTrackVR tracking and run this again.";
    }
    return check;
}

Check check_openvr_foveation(const Json& probe) {
    Check check{"openvr_foveation", "Foveation centre", Result::Fail, "", "", ""};
    if (!is_true(probe, "ok")) {
        check.status = Result::Skip;
        check.message = "skipped: no OpenVR session";
        return check;
    }
    const Json foveation = part_of(probe, "foveation", Json::value_t::object);
    if (!is_true(foveation, "available")) {
        const std::string where = text_of(foveation, "where");
        check.status = Result::Warn;
        check.message = "GetEyeTrackedFoveationCenter: " + (where == "None" || where.empty() ? "not available" : where);
        check.hint =
            "This build's OpenVR binding can't ask SteamVR for the eye-tracked foveation centre, so that last link is untested here; the "
            "other checks still cover the chain.";
        return check;
    }
    const Json samples = part_of(foveation, "samples", Json::value_t::array), errors = part_of(foveation, "errors", Json::value_t::array);
    check.detail = "via " + text_of(foveation, "where") + "\n";
    for (size_t i = 0; i < std::min<size_t>(samples.size(), 10); ++i) check.detail += (i ? "\n" : "") + samples[i].dump();
    if (!errors.empty()) {
        std::vector<std::string> first;
        for (size_t i = 0; i < std::min<size_t>(errors.size(), 3); ++i) {
            first.push_back(errors[i].is_string() ? errors[i].get<std::string>() : errors[i].dump());
        }
        check.detail += "\nerrors: " + joined(first, "; ");
    }
    if (samples.empty()) {
        check.message = "GetEyeTrackedFoveationCenter returned no values";
    } else if (std::any_of(samples.begin(), samples.end(), [&](const Json& sample) { return sample != samples[0]; })) {
        check.status = Result::Pass;
        check.message = fmt::format("returns values that change ({} samples over ~1 s)", samples.size());
    } else {
        check.status = Result::Warn;
        check.message = fmt::format("returns a value, but it did not change over {} samples", samples.size());
        check.hint =
            "Look around (move your eyes) while the check runs; if the value never changes, SteamVR is not using EyeTrackVR's gaze for it.";
    }
    return check;
}

std::vector<Check> run_checks(const Settings& settings, const Probes& probes) {
    const Probes p = complete(probes);
    if (!p.supported()) {
        return {{"platform", "This device", Result::Skip, "foveated rendering support is not available here, so EyeTrackVR publishes no gaze for VR",
                 "",
                 "Nothing to check on this device: EyeTrackVR's SteamVR driver and OpenXR layer are for Windows and Linux PCs. On a Steam "
                 "Frame the headset's own eye tracking does this."}};
    }
    std::vector<Check> out;
    const std::string openxr_only = openxr_only_runtime(p);
    const auto status_of = [&](const char* id) { return by_id(out, id)->status; };
    // requires_id: a check before this one, or nullptr
    const auto run = [&](const char* id, const char* title, const char* requires_id, const std::function<Check()>& check) {
        if (const Check* prior = requires_id ? by_id(out, requires_id) : nullptr;
            prior && (prior->status == Result::Fail || prior->status == Result::Skip)) {
            out.push_back({id, title, Result::Skip,
                           fmt::format("skipped: {} {}", prior->title, prior->status == Result::Skip ? "was skipped" : "failed"), "", ""});
            return;
        }
        try {
            out.push_back(check());
        } catch (const std::exception& e) {  // a diagnostic must always produce its report
            out.push_back({id, title, Result::Fail, fmt::format("check crashed: {}", e.what()), "", ""});
        }
    };

    run("setting", "Setting", nullptr, [&] { return check_setting(settings); });
    run("publisher", "Publisher", "setting", [&] { return check_publisher(p); });
    run("mutex", "Publisher mutex", "setting", [&] { return check_mutex(p); });
    run("driver", "SteamVR driver", "setting", [&] { return check_driver(p, openxr_only); });
    run("openxr_layer", "OpenXR layer", "setting", [&] { return check_layer(p, openxr_only); });
    run("steamvr", "SteamVR running", nullptr, [&] { return check_steamvr_running(p, openxr_only); });
    const bool running = status_of("steamvr") == Result::Pass;
    run("vrserver_log", "SteamVR log", "driver", [&] { return check_vrserver_log(p, running); });
    std::optional<Json> probe;
    const auto openvr = [&]() -> const Json& {
        if (!probe) probe = p.openvr_probe();
        return *probe;
    };
    run("openvr_hmd", "OpenVR HMD", "steamvr", [&] { return check_openvr_hmd(openvr()); });
    run("openvr_foveation", "Foveation centre", "steamvr", [&] { return check_openvr_foveation(openvr()); });
    // The OpenXR side, any runtime
    run("openxr_runtime", "OpenXR runtime", nullptr, [&] { return check_xr_runtime(p); });
    run("quad_views", "Quad-Views-Foveated", nullptr, [&] { return check_quad_views(p); });
    const bool gaze_ready = status_of("publisher") == Result::Pass, driver_ok = status_of("driver") == Result::Pass;
    run("openxr_apps", "OpenXR games", "setting", [&] { return check_xr_apps(p, gaze_ready, driver_ok); });
    return out;
}

std::string next_steps(const std::vector<Check>& checks) {
    if (checks.size() == 1 && checks[0].id == "platform") return checks[0].hint;
    const auto first = [&](Result status) {
        const auto found = std::find_if(checks.begin(), checks.end(), [&](const Check& check) { return check.status == status; });
        return found == checks.end() ? nullptr : &*found;
    };
    const auto advice = [](const Check& check) { return check.title + ". " + (check.hint.empty() ? check.message : check.hint); };
    if (const Check* failed = first(Result::Fail)) return "First failure: " + advice(*failed);
    if (const Check* warned = first(Result::Warn)) return "Nothing failed. First warning: " + advice(*warned);
    const auto has = [&](const char* id, Result status) {
        const Check* check = by_id(checks, id);
        return check && check->status == status;
    };
    if (has("steamvr", Result::Skip) && by_id(checks, "steamvr")->message.rfind("SteamVR is not", 0) == 0) {
        if (has("openxr_apps", Result::Pass)) {
            return "Nothing failed: EyeTrackVR publishes fresh gaze and the OpenXR layer serves it to your game.";
        }
        return "Nothing failed. SteamVR is not installed, so only the OpenXR path was checked: EyeTrackVR's OpenXR layer is installed. Start "
               "an OpenXR game while EyeTrackVR tracks and run this again to see what it gets.";
    }
    if (has("openvr_hmd", Result::Skip) || has("openvr_foveation", Result::Skip)) {
        return "Nothing failed, but the SteamVR checks were skipped. Run this again with SteamVR running.";
    }
    return "Every link works: EyeTrackVR publishes fresh gaze, SteamVR loaded the driver and attached it to the headset, and OpenVR apps see "
           "eye gaze support.";
}

std::string format_report(const std::vector<Check>& checks, const std::string& when) {
    size_t width = 0;
    for (const Check& check : checks) width = std::max(width, check.title.size());
    std::string out = fmt::format("EyeTrackVR VR eye gaze self-test, {}\n\n", when.empty() ? now_text() : when);
    for (const Check& check : checks) out += fmt::format("{}  {:<{}}  {}\n", label(check.status), check.title, width, check.message);
    bool first = true;
    for (const Check& check : checks) {
        if (check.detail.empty()) continue;
        if (first) out += "\nDetails:\n";
        first = false;
        out += fmt::format("  {}:\n", check.title);
        for (size_t at = 0; at < check.detail.size();) {
            const size_t end = std::min(check.detail.find('\n', at), check.detail.size());
            out += "    " + check.detail.substr(at, end - at) + "\n";
            at = end + 1;
        }
    }
    return out + "\nWhat to do next: " + next_steps(checks) + "\n";
}

int report_main() {
    ConfigStore config;
    config.load();
    const std::vector<Check> checks = run_checks(config.get()->settings);
    std::string text = format_report(checks);
    try {
        const fs::path file = log::directory() / kReportName;
        paths::atomic_write(file, text);
        text += "Saved to " + native_text(file) + "\n";
    } catch (const fs::filesystem_error&) {
        text += "Could not save the report next to the logs.\n";
    }
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
    return std::any_of(checks.begin(), checks.end(), [](const Check& check) { return check.status == Result::Fail; }) ? 1 : 0;
}

}  // namespace etvr::gaze_selftest
