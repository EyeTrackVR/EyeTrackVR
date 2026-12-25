#include "vr/steamvr_driver_registration.hpp"

#include <algorithm>
#include <mutex>

#include "core/log.hpp"
#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "vr/path_text.hpp"

namespace etvr::steamvr_driver {
namespace {

namespace fs = std::filesystem;
using OrderedJson = nlohmann::ordered_json;
const log::Logger logger("steamvr_driver_registration");

// The name in a driver folder's manifest, "" when it can't be read
std::string manifest_name(const fs::path& driver_dir) {
    try {
        return OrderedJson::parse(paths::read_file(driver_dir / kManifest)).at("name").get<std::string>();
    } catch (const std::exception&) {
        return "";
    }
}

// This install's, another install's, or a removed one's
bool is_ours(const std::string& entry) {
    fs::path path = paths::from_utf8(entry);
    if (!path.has_filename()) path = path.parent_path();  // ends with a slash
    std::error_code ec;
    if (fs::is_directory(path, ec)) return manifest_name(path) == kDriverName;
    // Gone: only our own folder layout counts as ours
    return path.filename() == kDriverName && path.parent_path().filename() == "steamvr_driver";
}

std::vector<std::string> driver_list(const OrderedJson& data) {
    std::vector<std::string> entries;
    const auto found = data.find("external_drivers");
    if (found == data.end() || !found->is_array()) return entries;
    for (const auto& entry : *found) {
        if (entry.is_string()) entries.push_back(entry.get<std::string>());
    }
    return entries;
}

}  // namespace

const char* status_text(Status status) {
    switch (status) {
        case Status::Registered: return "registered";
        case Status::AlreadyRegistered: return "already registered";
        case Status::Unregistered: return "unregistered";
        case Status::NotRegistered: return "not registered";
        case Status::NoSteamVr: return "SteamVR not installed";
        case Status::NoDriver: return "driver not bundled";
    }
    return "";
}

std::string binary_relpath() {
    if (os::kIsWindows) return "bin/win64/driver_eyetrackvr.dll";
    return os::is_arm64() ? "bin/linuxarm64/driver_eyetrackvr.so" : "bin/linux64/driver_eyetrackvr.so";
}

std::optional<fs::path> openvrpaths_file() {
    std::vector<fs::path> candidates;
    if (os::kIsWindows) {
        const std::string local = paths::env("LOCALAPPDATA");
        if (!local.empty()) candidates.push_back(paths::from_utf8(local) / "openvr" / "openvrpaths.vrpath");
    } else {
        const std::string config = paths::env("XDG_CONFIG_HOME");
        candidates.push_back((config.empty() ? paths::home_dir() / ".config" : paths::from_utf8(config)) / "openvr" / "openvrpaths.vrpath");
        // Flatpak Steam keeps its own config tree
        candidates.push_back(paths::home_dir() / ".var/app/com.valvesoftware.Steam/.config/openvr/openvrpaths.vrpath");
    }
    std::error_code ec;
    for (fs::path& candidate : candidates) {
        if (fs::is_regular_file(candidate, ec)) return std::move(candidate);
    }
    return std::nullopt;
}

fs::path expected_driver_dir() {
    const fs::path& source = paths::source_root();
    return (source.empty() ? paths::exe_dir() : source / "build") / "steamvr_driver" / kDriverName;
}

std::optional<fs::path> bundled_driver_dir(const fs::path& dir) {
    std::error_code ec;
    if (fs::is_regular_file(dir / kManifest, ec) && fs::is_regular_file(dir / binary_relpath(), ec)) return dir;
    return std::nullopt;
}

std::optional<OrderedJson> read_openvrpaths(const fs::path& paths_file) {
    try {
        OrderedJson data = OrderedJson::parse(paths::read_file(paths_file));
        if (!data.is_object()) return std::nullopt;
        return data;
    } catch (const std::exception& e) {
        logger.warning("SteamVR driver: cannot read {} ({})", paths::to_utf8(paths_file), e.what());
        return std::nullopt;
    }
}

std::optional<std::vector<std::string>> registered_entries(const std::optional<fs::path>& paths_file) {
    const auto data = paths_file ? read_openvrpaths(*paths_file) : std::nullopt;
    if (!data) return std::nullopt;
    std::vector<std::string> entries = driver_list(*data);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [](const std::string& entry) { return !is_ours(entry); }), entries.end());
    return entries;
}

bool same_path(const std::string& a, const std::string& b) {
    return path_text::native_key(paths::from_utf8(a)) == path_text::native_key(paths::from_utf8(b));
}

Status sync(bool enabled, const std::optional<fs::path>& paths_file, const std::optional<fs::path>& driver_dir) {
    static std::mutex one_at_a_time;
    if (!paths_file) return Status::NoSteamVr;
    if (enabled && !driver_dir) return Status::NoDriver;
    std::lock_guard lock(one_at_a_time);
    auto data = read_openvrpaths(*paths_file);
    if (!data) return Status::NotRegistered;
    const std::vector<std::string> entries = driver_list(*data);
    std::vector<std::string> wanted;
    std::copy_if(entries.begin(), entries.end(), std::back_inserter(wanted), [](const std::string& entry) { return !is_ours(entry); });
    if (enabled) wanted.push_back(path_text::native_text(*driver_dir));

    if (std::equal(wanted.begin(), wanted.end(), entries.begin(), entries.end(), same_path)) {
        return enabled ? Status::AlreadyRegistered : Status::NotRegistered;
    }
    (*data)["external_drivers"] = wanted;
    paths::atomic_write(*paths_file, data->dump(1, '\t', true) + "\n");
    const Status status = enabled ? Status::Registered : Status::Unregistered;
    logger.info("SteamVR driver {} ({}); restart SteamVR to apply", status_text(status), paths::to_utf8(enabled ? *driver_dir : *paths_file));
    return status;
}

std::optional<Status> sync_quietly(bool enabled) {
    try {
        const Status status = sync(enabled, openvrpaths_file(), enabled ? bundled_driver_dir() : std::nullopt);
        if (enabled && status == Status::NoDriver) {
            logger.warning("SteamVR driver not registered: no built driver found{}",
                           paths::source_root().empty() ? ""
                                                        : " (running from source: build it with `cmake -S native/steamvr_driver -B "
                                                          "build/steamvr_driver && cmake --build build/steamvr_driver --config Release`)");
        } else if (enabled && status == Status::NoSteamVr) {
            logger.info("SteamVR driver not registered: {}", status_text(status));
        }
        return status;
    } catch (const std::exception& e) {
        logger.error("SteamVR driver registration failed: {}", e.what());
        return std::nullopt;
    }
}

}  // namespace etvr::steamvr_driver
