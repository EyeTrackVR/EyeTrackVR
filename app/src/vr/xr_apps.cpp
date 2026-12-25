#include "vr/xr_apps.hpp"

#include <algorithm>
#include <chrono>
#include <limits>

#include "platform/os.hpp"
#include "platform/process.hpp"
#include "vr/json_text.hpp"
#include "vr/path_text.hpp"

namespace etvr::xr_apps {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

// Values of another type leave the field alone
void read(const json& data, const char* name, std::string& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_string()) field = found->get<std::string>();
}
void read(const json& data, const char* name, bool& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_boolean()) field = found->get<bool>();
}
void read(const json& data, const char* name, int64_t& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_number_integer()) field = found->get<int64_t>();
}

bool same_exe(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) return true;  // can't tell: trust the live pid
    if (a.find('\\') != std::string_view::npos || b.find('\\') != std::string_view::npos) {
        return path_text::windows_key(a) == path_text::windows_key(b);
    }
    const auto file = [](std::string_view exe) {
        constexpr std::string_view kReplaced = " (deleted)";  // Linux says this of an updated executable
        const bool replaced = exe.size() >= kReplaced.size() && exe.substr(exe.size() - kReplaced.size()) == kReplaced;
        return replaced ? exe.substr(0, exe.size() - kReplaced.size()) : exe;
    };
    return file(a) == file(b);
}

double age_s(const fs::path& file, std::error_code& ec) {
    const auto written = fs::last_write_time(file, ec);
    return ec ? 0 : std::chrono::duration<double>(fs::file_time_type::clock::now() - written).count();
}

}  // namespace

int64_t unix_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string XrApp::name() const {
    if (!app.empty()) return app;
    const std::string_view file = path_text::windows_name(exe);
    return file.empty() ? "pid " + std::to_string(pid) : std::string(file);
}
std::string XrApp::exe_name() const { return path_text::lower(path_text::windows_name(exe)); }
bool XrApp::gaze_recent(int64_t now_ms) const { return last_gaze_unix_ms != 0 && now_ms - last_gaze_unix_ms <= kGazeRecentMs; }

fs::path status_dir() {
    if (const std::string chosen = paths::env("ETVR_XR_STATUS_DIR"); !chosen.empty()) return paths::from_utf8(chosen);
    if (os::kIsWindows) {
        const std::string local = paths::env("LOCALAPPDATA");
        return local.empty() ? fs::path() : paths::from_utf8(local) / "EyeTrackVR" / "openxr_apps";
    }
    return os::kIsLinux ? fs::path("/dev/shm/eyetrackvr_openxr_apps_" + std::to_string(os::user_id())) : fs::path();
}

std::optional<XrApp> parse(std::string_view text, const std::string& key) {
    const json data = parse_json_lenient(text);
    if (!data.is_object()) return std::nullopt;
    const auto version = data.find("version"), pid = data.find("pid");
    if (version == data.end() || !version->is_number() || *version != 1) return std::nullopt;
    if (pid == data.end() || !pid->is_number_integer()) return std::nullopt;
    const auto id = pid->get<int64_t>();
    if (id < std::numeric_limits<int>::min() || id > std::numeric_limits<int>::max()) return std::nullopt;
    XrApp app;
    app.pid = static_cast<int>(id);
    app.key = key;
    read(data, "exe", app.exe);
    read(data, "app", app.app);
    read(data, "engine", app.engine);
    read(data, "runtime", app.runtime);
    read(data, "system", app.system);
    read(data, "graphics", app.graphics);
    read(data, "eye_gaze_enabled", app.eye_gaze_enabled);
    read(data, "quad_views_requested", app.quad_views_requested);
    read(data, "gaze_source", app.gaze_source);
    read(data, "gaze_published", app.gaze_published);
    if (const auto found = data.find("supports_reported"); found != data.end() && found->is_boolean()) app.supports_reported = found->get<bool>();
    read(data, "qvf", app.qvf);
    read(data, "qvf_gaze_reads", app.qvf_gaze_reads);
    read(data, "app_gaze_reads", app.app_gaze_reads);
    read(data, "last_gaze_unix_ms", app.last_gaze_unix_ms);
    read(data, "updated_unix_ms", app.updated_unix_ms);
    return app;
}

ReadOptions::ReadOptions() : keep_unseen_a_day(!os::kIsWindows) {}

std::vector<XrApp> read_apps(const fs::path& directory, const ReadOptions& options) {
    std::vector<XrApp> apps;
    if (directory.empty()) return apps;
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == ".json") files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    if (files.size() > kMaxFiles) files.resize(kMaxFiles);
    for (const fs::path& file : files) {
        const auto size = fs::file_size(file, ec);
        if (ec || size > kMaxFileBytes) continue;
        std::optional<XrApp> app;
        try {
            app = parse(paths::read_file(file), paths::to_utf8(file.stem()));
        } catch (const fs::filesystem_error&) {
            continue;  // being replaced right now
        }
        if (!app) continue;
        const bool alive = options.alive ? options.alive(app->pid) : process::pid_alive(app->pid);
        if (alive && same_exe(app->exe, options.exe_of ? options.exe_of(app->pid) : process::executable_of(app->pid))) {
            apps.push_back(std::move(*app));
        } else if (options.cleanup && (!options.keep_unseen_a_day || age_s(file, ec) > kUnseenDeleteS)) {
            fs::remove(file, ec);
        }
    }
    std::stable_sort(apps.begin(), apps.end(), [](const XrApp& a, const XrApp& b) { return a.updated_unix_ms > b.updated_unix_ms; });
    return apps;
}

const XrApp* for_pid(const std::vector<XrApp>& apps, int pid) {
    const XrApp* newest = nullptr;
    for (const XrApp& app : apps) {
        if (app.pid != pid) continue;
        if (app.gaze_source != kGazeNone) return &app;
        if (!newest) newest = &app;
    }
    return newest;
}

const XrApp* foreground(const std::vector<XrApp>& apps, int64_t now_ms) {
    if (apps.empty()) return nullptr;
    const auto reading = std::find_if(apps.begin(), apps.end(), [&](const XrApp& app) { return app.gaze_recent(now_ms); });
    if (reading != apps.end()) return &*reading;
    const auto served = std::find_if(apps.begin(), apps.end(), [](const XrApp& app) { return app.gaze_source != kGazeNone; });
    return served != apps.end() ? &*served : &apps.front();
}

}  // namespace etvr::xr_apps
