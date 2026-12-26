#include "vr/xr_runtime.hpp"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "platform/os.hpp"
#include "platform/registry.hpp"
#include "vr/json_text.hpp"
#include "vr/path_text.hpp"

namespace etvr::xr_runtime {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

// Lower-case parts of the manifest path, runtime or library name; the first match wins
constexpr std::pair<std::string_view, Kind> kKinds[] = {
    {"steamxr", Kind::SteamVr},
    {"steamvr", Kind::SteamVr},
    {"virtualdesktop", Kind::Vdxr},
    {"virtual desktop", Kind::Vdxr},
    {"vdxr", Kind::Vdxr},
    {"mixedrealityruntime", Kind::Wmr},
    {"windows mixed reality", Kind::Wmr},
    {"oculus", Kind::Oculus},
    {"pimax", Kind::Pimax},
    {"varjo", Kind::Varjo},
    {"wivrn", Kind::Wivrn},
    {"monado", Kind::Monado},
};

const char* kind_name(Kind kind) {
    switch (kind) {
        case Kind::SteamVr: return "SteamVR";
        case Kind::Vdxr: return "Virtual Desktop (VDXR)";
        case Kind::Wmr: return "Windows Mixed Reality";
        case Kind::Oculus: return "Meta Quest Link";
        case Kind::Pimax: return "PimaxXR";
        case Kind::Varjo: return "Varjo";
        case Kind::Monado: return "Monado";
        case Kind::Wivrn: return "WiVRn";
        case Kind::Other: break;
    }
    return "";
}

std::string string_field(const json& object, const char* name) {
    const auto found = object.find(name);
    return found != object.end() && found->is_string() ? found->get<std::string>() : "";
}

}  // namespace

Kind kind_of(std::string_view text) {
    const std::string lower = path_text::lower(text);
    for (const auto& [marker, kind] : kKinds) {
        if (lower.find(marker) != std::string::npos) return kind;
    }
    return Kind::Other;
}

Runtime describe(const std::string& manifest, const ReadText& read) {
    Runtime runtime;
    runtime.manifest = manifest;
    std::string library;
    try {
        const json data = parse_json_lenient(read ? read(manifest) : paths::read_file(paths::from_utf8(manifest)));
        const auto found = data.is_object() ? data.find("runtime") : data.end();
        if (found != data.end() && found->is_object()) {
            runtime.name = string_field(*found, "name");
            library = string_field(*found, "library_path");
        }
    } catch (const fs::filesystem_error&) {
        runtime.exists = false;
    }
    runtime.kind = kind_of(manifest + " " + runtime.name + " " + library);
    if (runtime.name.empty()) runtime.name = kind_name(runtime.kind);
    if (runtime.name.empty()) {
        runtime.name = manifest.find('\\') != std::string::npos ? std::string(path_text::windows_name(manifest))
                                                                 : manifest.substr(manifest.find_last_of('/') + 1);
    }
    return runtime;
}

std::vector<std::string> linux_candidates(const GetEnv& env, const std::string& arch) {
    std::vector<std::string> dirs;
    if (std::string home = env("XDG_CONFIG_HOME"); !home.empty()) {
        dirs.push_back(std::move(home));
    } else if (home = env("HOME"); !home.empty()) {
        dirs.push_back(home + (home.back() == '/' ? ".config" : "/.config"));
    }
    std::string system = env("XDG_CONFIG_DIRS");
    if (system.empty()) system = "/etc/xdg";
    for (size_t start = 0; start <= system.size();) {
        const size_t end = std::min(system.find(':', start), system.size());
        if (end > start) dirs.push_back(system.substr(start, end - start));
        start = end + 1;
    }
    dirs.emplace_back("/etc");
    std::vector<std::string> files;
    for (const std::string& dir : dirs) {
        files.push_back(dir + "/openxr/1/active_runtime." + arch + ".json");
        files.push_back(dir + "/openxr/1/active_runtime.json");
    }
    return files;
}

std::optional<Runtime> active_runtime(const GetEnv& env) {
    if (const std::string chosen = env("XR_RUNTIME_JSON"); !chosen.empty()) return describe(chosen);
    if (os::kIsWindows) {
        const auto manifest = system_registry().get_string(Registry::Root::LocalMachine, "SOFTWARE\\Khronos\\OpenXR\\1", "ActiveRuntime");
        return manifest && !manifest->empty() ? std::optional(describe(*manifest)) : std::nullopt;
    }
    if (os::kIsLinux) {
        std::string arch = os::machine();
        if (arch.empty()) arch = "x86_64";
        std::error_code ec;
        for (const std::string& file : linux_candidates(env, arch)) {
            if (!fs::is_regular_file(paths::from_utf8(file), ec)) continue;
            const fs::path real = fs::canonical(paths::from_utf8(file), ec);
            return describe(ec ? file : paths::to_utf8(real));
        }
    }
    return std::nullopt;
}

}  // namespace etvr::xr_runtime
