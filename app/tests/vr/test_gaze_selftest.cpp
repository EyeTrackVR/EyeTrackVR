// "Check VR eye gaze": the reports are the Python app's (golden/vr_gaze_selftest.py), then the probes behind them
#include <fstream>

#include "doctest.h"
#include "fake_openvr.hpp"
#include "platform/named_mutex.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "vr/gaze_selftest.hpp"
#include "vr/steamvr_driver_registration.hpp"

using namespace etvr;
using namespace etvr::gaze_selftest;
namespace fs = std::filesystem;
using private_files::TempDir;

namespace {

std::string unique(const char* what) { return std::string(what) + std::to_string(process::current_pid()); }

// The case with its changes, merged as the generator does
void merge(Json& base, const Json& change) {
    for (const auto& [key, value] : change.items()) {
        if (value.is_object() && base.contains(key) && base[key].is_object()) {
            merge(base[key], value);
        } else {
            base[key] = value;
        }
    }
}

template <class T>
std::optional<T> maybe(const Json& value) {
    return value.is_null() ? std::nullopt : std::optional(value.get<T>());
}
std::optional<fs::path> maybe_path(const Json& value) { return value.is_null() ? std::nullopt : std::optional<fs::path>(value.get<std::string>()); }

xr_apps::XrApp xr_app(const Json& fields) {
    xr_apps::XrApp app;
    app.pid = fields.value("pid", 0);
    app.exe = fields.value("exe", "");
    app.app = fields.value("app", "");
    app.runtime = fields.value("runtime", "");
    app.system = fields.value("system", "");
    app.graphics = fields.value("graphics", "");
    app.gaze_source = fields.value("gaze_source", "none");
    app.eye_gaze_enabled = fields.value("eye_gaze_enabled", false);
    app.quad_views_requested = fields.value("quad_views_requested", false);
    if (fields.contains("supports_reported")) app.supports_reported = fields["supports_reported"].get<bool>();
    app.qvf = fields.value("qvf", false);
    app.qvf_gaze_reads = fields.value("qvf_gaze_reads", 0);
    app.app_gaze_reads = fields.value("app_gaze_reads", 0);
    app.last_gaze_unix_ms = fields.value("recent", false) ? int64_t{1} << 53 : 0;
    return app;
}

xr_runtime::Kind kind(const std::string& name) { return name == "vdxr" ? xr_runtime::Kind::Vdxr : xr_runtime::Kind::SteamVr; }

Probes probes_for(const Json& c, int64_t now_ns) {
    Probes p;
    p.supported = [&c] { return c["supported"].get<bool>(); };
    p.now_ns = [now_ns] { return now_ns; };
    p.clock_id = [] { return std::optional<uint32_t>(1); };
    p.read_gaze = [&c, now_ns] {
        GazeBlock block;
        block.exists = c["gaze"]["exists"];
        block.where = c["gaze"]["where"];
        if (const Json& given = c["gaze"]["sample"]; !given.is_null()) {
            gaze_shm::GazeSample sample;
            sample.clock = given["clock"];
            sample.sample_count = given["count"];
            sample.pid = given["pid"];
            sample.publish_time_ns = now_ns - given["age_ns"].get<int64_t>();
            sample.eyes.fill({given["direction"].get<gaze_shm::Direction>(), 0.5, 0.75, given["flags"].get<uint32_t>()});
            block.sample = sample;
        }
        return block;
    };
    p.mutex_exists = [&c] { return maybe<bool>(c["mutex"]); };
    p.driver_state = [&c] {
        const Json& d = c["driver"];
        DriverState state;
        state.expected_dir = "eyetrackvr";
        state.binary_relpath = "driver.dll";
        state.has_manifest = d["manifest"];
        state.has_binary = d["binary"];
        state.paths_file = maybe_path(d["paths_file"]);
        state.registered = maybe<std::vector<std::string>>(d["registered"]);
        state.steamvr_setting = d["setting"];
        return state;
    };
    p.layer_state = [&c] {
        return LayerState{"layer", c["layer"]["bundled"], c["layer"]["installed"], c["layer"]["entries"].get<std::vector<std::string>>()};
    };
    p.eac_running = [&c] { return c["eac"].get<bool>(); };
    p.steamvr_running = [&c] { return c["steamvr"].get<bool>(); };
    p.vrserver_log = [&c] {
        return LogTail{maybe_path(c["log"]["path"]), c["log"]["text"], c["log"]["searched"].get<std::vector<std::string>>()};
    };
    p.openvr_probe = [&c] { return c["probe"]; };
    p.xr_runtime = [&c]() -> std::optional<xr_runtime::Runtime> {
        const Json& r = c["runtime"];
        if (r.is_null()) return std::nullopt;
        return xr_runtime::Runtime{r["manifest"], r["name"], kind(r["kind"]), r["exists"]};
    };
    p.xr_apps = [&c] {
        std::vector<xr_apps::XrApp> apps;
        for (const Json& fields : c["xr_apps"]) apps.push_back(xr_app(fields));
        return apps;
    };
    p.quad_views = [&c] { return maybe<bool>(c["quad_views"]); };
    p.from_source = c["from_source"].get<bool>();
    return p;
}

const Json& golden() {
    static const Json data = Json::parse(paths::read_file(ETVR_FIXTURES "/vr/gaze_selftest.json"));
    return data;
}

}  // namespace

TEST_CASE("the reports are the Python app's") {
    const Json& data = golden();
    CHECK(data["cases"].size() > 50);
    for (const auto& [name, expected] : data["cases"].items()) {
        CAPTURE(name);
        Json c = data["base"];
        merge(c, expected["change"]);
        Settings settings;
        settings.gui_foveation_gaze = c["setting"];
        const std::string report = format_report(run_checks(settings, probes_for(c, data["now_ns"])), "2026-11-14 10:10:00");
        CHECK(report == expected["report"].get<std::string>());
    }
}

TEST_CASE("a probe that throws is a failed check, not a crash") {
    const Json c = golden()["base"];
    Probes probes = probes_for(c, golden()["now_ns"]);
    int openvr = 0;
    probes.openvr_probe = [&] {
        ++openvr;
        return c["probe"];
    };
    probes.layer_state = []() -> LayerState { throw std::runtime_error("boom"); };
    Settings settings;
    const auto checks = run_checks(settings, probes);
    CHECK(checks.size() == 12);
    CHECK(checks[4].status == Result::Fail);
    CHECK(checks[4].message.find("boom") != std::string::npos);
    CHECK(checks[7].status == Result::Pass);
    CHECK(openvr == 1);
    probes.steamvr_running = [] { return false; };
    run_checks(settings, probes);
    CHECK(openvr == 1);  // the probe never starts SteamVR
}

TEST_CASE("the log is read from its last session, in whole lines") {
    const std::string start = "t [Info] - vrserver 2.18.4 startup with PID=1, config=x\r\n";
    const std::string loaded = "t [Info] - Loaded server driver eyetrackvr (IServerTrackedDeviceProvider_004) from C:\\d.dll\r\n";
    const std::string text = start + loaded + "t [Info] - eyetrackvr: Attach via shim to device 0: CreateEyeTrackingComponent -> None (0)\r\n" +
                             start + "t [Info] - Loaded server driver eyetrackvr2 from x\r\nt [Info] - other: eyetrackvr: not ours\r\n";
    LogFindings found = parse_vrserver_log(text);
    CHECK(found.session_found);
    CHECK_FALSE(found.loaded);
    CHECK_FALSE(found.attach_error);
    CHECK(found.driver_lines.empty());
    found = parse_vrserver_log(loaded + "t [Info] - eyetrackvr: UpdateEyeTrackingComponent -> InvalidHandle (-3)");
    CHECK_FALSE(found.session_found);  // it began before the part that was read
    CHECK(found.loaded);
    CHECK(found.update_error == "InvalidHandle (-3)");

    const TempDir tmp("etvr-selftest-");
    paths::atomic_write(tmp.path() / "vrserver.txt", "first line that gets cut\n" + text);
    CHECK(read_tail(tmp.path() / "vrserver.txt", text.size() + 5) == text);
    CHECK(read_tail(tmp.path() / "vrserver.txt").size() == text.size() + 25);
    CHECK_THROWS_AS(read_tail(tmp.path() / "missing"), fs::filesystem_error);
}

TEST_CASE("the driver's and the log's places come from openvrpaths.vrpath") {
    const TempDir tmp("etvr-selftest-");
    const fs::path ours = tmp.path() / "install" / "eyetrackvr", config = tmp.path() / "Steam" / "config", logs = tmp.path() / "Steam" / "logs";
    const fs::path paths_file = tmp.path() / "openvrpaths.vrpath", settings = config / "steamvr.vrsettings";
    fs::create_directories((ours / steamvr_driver::binary_relpath()).parent_path());
    fs::create_directories(config);
    paths::atomic_write(ours / steamvr_driver::binary_relpath(), "x");
    paths::atomic_write(ours / steamvr_driver::kManifest, R"({"name": "eyetrackvr"})");
    const Json openvr = {{"external_drivers", {"C:\\other", paths::to_utf8(ours)}}, {"config", {paths::to_utf8(config)}},
                         {"log", {paths::to_utf8(logs)}}};
    paths::atomic_write(paths_file, openvr.dump());

    paths::atomic_write(settings, R"({"driver_eyetrackvr": {"enable": false}})");
    DriverState state = driver_state(ours, paths_file);
    CHECK(state.has_manifest);
    CHECK(state.has_binary);
    CHECK(state.registered == std::vector<std::string>{paths::to_utf8(ours)});
    CHECK(state.steamvr_setting == "disabled");
    paths::atomic_write(settings, R"({"driver_eyetrackvr": {"blocked_by_safe_mode": true}})");
    CHECK(driver_state(ours, paths_file).steamvr_setting == "blocked_by_safe_mode");
    paths::atomic_write(settings, R"({"driver_eyetrackvr": {"enable": true}})");
    CHECK(driver_state(ours, paths_file).steamvr_setting.empty());
    CHECK_FALSE(driver_state(tmp.path() / "no", std::nullopt).registered);

    const fs::path elsewhere = tmp.path() / "NoSteam";
    LogTail tail = find_vrserver_log(paths_file, {elsewhere});
    CHECK_FALSE(tail.path);
    CHECK(tail.searched.size() == 2);  // the same folder twice counts once
    fs::create_directories(logs);
    paths::atomic_write(logs / "vrserver.txt", "hello\n");
    tail = find_vrserver_log(paths_file, {elsewhere});
    CHECK(tail.path == logs / "vrserver.txt");
    CHECK(tail.text == "hello\n");
}

TEST_CASE("the gaze block is read, never made") {
    if (!gaze_shm::clock_id()) {
        CHECK_FALSE(read_gaze_block("x").exists);
        return;
    }
#ifdef _WIN32
    const std::string name = unique("Local\\EyeTrackVR.Gaze.test."), mutex_name = unique("Local\\eyetrackvr-osc-gaze-test-");
#else
    const std::string name = unique("/dev/shm/eyetrackvr_gaze_test_"), mutex_name = unique("eyetrackvr-osc-gaze-test-");
#endif
    CHECK_FALSE(read_gaze_block(name).exists);
    CHECK_FALSE(read_gaze_block(name).exists);
    double now = 10;
    GazeBlockReader reader(name, mutex_name, [&] { return now; });
    CHECK_FALSE(reader.read());
    NamedMutex mutex(mutex_name);
    mutex.acquire();
    gaze_shm::GazeEye eye;
    eye.flags = gaze_shm::kFlagGazeValid;
    {
        gaze_shm::GazeSharedMemory writer(name);
        REQUIRE(writer.open());
        writer.publish(eye, eye);
        const GazeBlock block = read_gaze_block(name);
        CHECK(block.exists);
        REQUIRE(block.sample);
        CHECK(block.sample->sample_count == 1);
        CHECK((block.sample->eyes[gaze_shm::kCombined].flags & gaze_shm::kFlagGazeValid) != 0);
        now += 0.5;
        CHECK_FALSE(reader.read());  // not looked for at every call
        now += 1;
        CHECK(reader.read()->sample_count == 1);
    }
    gaze_shm::GazeSharedMemory again(name);  // EyeTrackVR restarted
    REQUIRE(again.open());
    again.publish(eye, eye);
    again.publish(eye, eye);
    std::optional<gaze_shm::GazeSample> sample;
    for (int i = 0; i < 6 && !(sample && sample->sample_count == 2); ++i) {
        now += 1.1;
        sample = reader.read();
    }
    REQUIRE(sample);
    CHECK(sample->sample_count == 2);
}

TEST_CASE("the OpenVR probe says what an OpenVR app sees") {
    FakeSteamVr steam;
    steam.lacks_property = true;
    const Json payload = openvr_probe_payload([&] { return std::make_unique<FakeSession>(steam); });
    CHECK(payload["ok"] == true);
    CHECK(payload["hmd_connected"] == true);
    CHECK(payload["tracking_system"] == "lighthouse");
    CHECK(payload["model"].is_null());
    CHECK(payload["prop"] == Json{{"value", true}, {"code", 0}, {"error", "TrackedProp_Success"}});
    CHECK(payload["foveation"]["available"] == false);
    CHECK(steam.closed);
    CHECK(check_openvr_hmd(payload).status == Result::Pass);
    CHECK(check_openvr_foveation(payload).status == Result::Warn);

    const Json failed = openvr_probe_payload([]() -> std::unique_ptr<OpenVrSession> {
        throw OpenVrInitError(::vr::VRInitError_Init_NoServerForBackgroundApp, "InitError");
    });
    CHECK(failed["ok"] == false);
    CHECK(failed["error"] == "InitError");
}

TEST_CASE("the probe's child process may fail in any way") {
    std::vector<std::string> command;
    process::RunResult result;
    std::string file;
    const auto run = [&](const std::vector<std::string>& args, const process::RunOptions&) {
        command = args;
        if (!file.empty()) std::ofstream(paths::from_utf8(args.back())) << file;
        return result;
    };
    file = "noise\n{\"ok\": true, \"model\": \"X\"}\n";
    CHECK(run_openvr_probe(1, run) == Json{{"ok", true}, {"model", "X"}});
    CHECK(command[command.size() - 2] == kProbeArgument);
    file.clear();
    result.out = "{\"ok\": false}";
    CHECK(run_openvr_probe(1, run) == Json{{"ok", false}});
    result.out.clear();
    result.code = 3;
    result.err = "one\ntwo\nthree\nfour\n";
    CHECK(run_openvr_probe(1, run)["error"] == "the OpenVR probe exited with code 3 and no result. two three four");
    result.timed_out = true;
    CHECK(run_openvr_probe(20, run)["error"] == "the OpenVR probe did not finish within 20 s");
}
