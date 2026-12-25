#include "vr/openxr_layer_registration.hpp"

#include <algorithm>
#include <mutex>

#include <nlohmann/json.hpp>

#include "core/log.hpp"
#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "vr/path_text.hpp"

namespace etvr::openxr_layer {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("openxr_layer_registration");

std::string manifest_path(const fs::path& layer_dir) { return path_text::native_text(layer_dir / kManifest); }

// Values of the layers key whose manifest is EyeTrackVR's, of any install
std::vector<std::pair<std::string, RegistryValue>> our_values(const Registry& registry) {
    auto values = registry.values(Registry::Root::CurrentUser, kRegistryKey);
    const std::string ours = path_text::lower(kManifest);
    values.erase(std::remove_if(values.begin(), values.end(),
                                [&](const auto& v) { return path_text::lower(path_text::windows_name(v.first)) != ours; }),
                 values.end());
    return values;
}

bool switched_on(const RegistryValue& value) {
    const auto* number = std::get_if<int64_t>(&value);
    return number && *number == 0;
}

// The bundled manifest with the library's absolute path, for an install outside the layer folder
std::string manifest_for(const fs::path& layer_dir) {
    auto data = nlohmann::ordered_json::parse(paths::read_file(layer_dir / kManifest));
    data.at("api_layer")["library_path"] = paths::to_utf8(layer_dir / library_name());
    return data.dump(4, ' ', true) + "\n";
}

Status sync_registry(bool enabled, const fs::path& layer_dir, Registry& registry) {
    const std::string wanted = enabled ? manifest_path(layer_dir) : "";
    const std::string wanted_key = path_text::windows_key(wanted);
    bool changed = false, installed = false;
    for (const auto& [name, value] : our_values(registry)) {
        if (enabled && path_text::windows_key(name) == wanted_key) {
            installed = switched_on(value);
        } else {
            registry.remove(kRegistryKey, name);  // turned off, or another install's copy
            changed = true;
        }
    }
    if (enabled && !installed) {
        registry.set_dword(kRegistryKey, wanted, 0);
        changed = true;
    }
    if (enabled) return changed ? Status::Installed : Status::AlreadyInstalled;
    return changed ? Status::Removed : Status::NotInstalled;
}

bool holds(const fs::path& file, const std::string& content) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return false;
    try {
        return paths::read_file(file) == content;
    } catch (const fs::filesystem_error&) {
        return false;
    }
}

Status sync_files(bool enabled, const fs::path& layer_dir, const fs::path& implicit_dir) {
    const fs::path target = implicit_dir / kManifest;
    if (!enabled) {
        std::error_code ec;
        if (!fs::is_regular_file(target, ec)) return Status::NotInstalled;
        fs::remove(target);
        return Status::Removed;
    }
    const std::string content = manifest_for(layer_dir);
    if (holds(target, content)) return Status::AlreadyInstalled;
    fs::create_directories(implicit_dir);
    paths::atomic_write(target, content);
    return Status::Installed;
}

}  // namespace

const char* status_text(Status status) {
    switch (status) {
        case Status::Installed: return "installed";
        case Status::AlreadyInstalled: return "already installed";
        case Status::Removed: return "removed";
        case Status::NotInstalled: return "not installed";
        case Status::NoLayer: return "layer not bundled";
    }
    return "";
}

std::string library_name() { return os::kIsWindows ? std::string(kLayerName) + ".dll" : "lib" + std::string(kLayerName) + ".so"; }

fs::path expected_layer_dir() {
    if (paths::source_root().empty()) return paths::exe_dir() / "openxr_layer";
    return paths::source_root() / "build" / "openxr_layer" / "eyetrackvr_openxr_layer";
}

std::optional<fs::path> bundled_layer_dir(const fs::path& dir) {
    std::error_code ec;
    if (fs::is_regular_file(dir / kManifest, ec) && fs::is_regular_file(dir / library_name(), ec)) return dir;
    return std::nullopt;
}

Target default_target() {
    if (os::kIsWindows) return {&system_registry(), {}};
    const std::string data = paths::env("XDG_DATA_HOME");
    const fs::path base = data.empty() ? paths::home_dir() / ".local" / "share" : paths::from_utf8(data);
    return {nullptr, base / "openxr" / "1" / "api_layers" / "implicit.d"};
}

std::vector<std::string> installed_entries(const Target& target) {
    std::vector<std::string> entries;
    if (target.registry) {
        for (const auto& [name, value] : our_values(*target.registry)) {
            if (switched_on(value)) entries.push_back(name);
        }
        return entries;
    }
    std::error_code ec;
    const fs::path file = target.implicit_dir / kManifest;
    if (fs::is_regular_file(file, ec)) entries.push_back(paths::to_utf8(file));
    return entries;
}

bool is_installed(const fs::path& layer_dir, const Target& target) {
    if (target.registry) {
        const std::string wanted = path_text::windows_key(manifest_path(layer_dir));
        const auto ours = our_values(*target.registry);
        return !ours.empty() && std::all_of(ours.begin(), ours.end(), [&](const auto& v) {
            return path_text::windows_key(v.first) == wanted && switched_on(v.second);
        });
    }
    try {
        return holds(target.implicit_dir / kManifest, manifest_for(layer_dir));
    } catch (const std::exception&) {
        return false;  // no layer there, or a manifest that isn't one
    }
}

Status sync(bool enabled, const std::optional<fs::path>& layer_dir, const Target& target) {
    static std::mutex one_at_a_time;
    if (enabled && !layer_dir) return Status::NoLayer;
    const fs::path dir = enabled ? *layer_dir : fs::path();
    Status status;
    {
        std::lock_guard lock(one_at_a_time);
        status = target.registry ? sync_registry(enabled, dir, *target.registry) : sync_files(enabled, dir, target.implicit_dir);
    }
    if (status == Status::Installed || status == Status::Removed) {
        logger.info("OpenXR eye gaze layer {} ({}); restart games to apply", status_text(status), path_text::native_text(dir));
    }
    return status;
}

std::optional<Status> sync_quietly(bool enabled) {
    try {
        const Status status = sync(enabled, enabled ? bundled_layer_dir() : std::nullopt);
        if (enabled && status == Status::NoLayer) {
            logger.warning("OpenXR eye gaze layer not installed: no built layer found{}",
                           paths::source_root().empty() ? ""
                                                        : " (running from source: build it with `cmake -S native/openxr_layer -B "
                                                          "build/openxr_layer && cmake --build build/openxr_layer --config Release`)");
        }
        return status;
    } catch (const std::exception& e) {
        logger.error("OpenXR layer registration failed: {}", e.what());
        return std::nullopt;
    }
}

}  // namespace etvr::openxr_layer
