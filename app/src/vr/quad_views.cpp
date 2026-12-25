#include "vr/quad_views.hpp"

#include <fmt/format.h>

#include <algorithm>

#include "core/log.hpp"
#include "platform/sha256.hpp"
#include "vr/path_text.hpp"

namespace etvr::quad_views {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("quad_views");

constexpr const char* kLayersKey = "SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit";
// The value name is the manifest path: <Program Files>\OpenXR-Quad-Views-Foveated\openxr-api-layer.json
constexpr std::string_view kManifestSuffix = "\\openxr-quad-views-foveated\\openxr-api-layer.json";
constexpr std::string_view kSettingsMarker = "# Written by EyeTrackVR";

struct Copies {
    bool on = false;
    std::string off;  // the first one that is on disk but not switched on
};

Copies find_copies(const Registry& registry, const FileExists& exists) {
    Copies found;
    for (const auto& [path, value] : registry.values(Registry::Root::LocalMachine, kLayersKey)) {
        const std::string lower = path_text::lower(path);
        if (lower.size() < kManifestSuffix.size() || lower.compare(lower.size() - kManifestSuffix.size(), std::string::npos, kManifestSuffix) != 0) {
            continue;
        }
        std::error_code ec;
        if (!(exists ? exists(path) : fs::is_regular_file(paths::from_utf8(path), ec))) continue;
        const auto* number = std::get_if<int64_t>(&value);
        if (number && *number == 0) {
            found.on = true;
        } else if (found.off.empty()) {
            found.off = path;
        }
    }
    return found;
}

fs::path local_app_data() {
    const std::string local = paths::env("LOCALAPPDATA");
    return local.empty() ? paths::home_dir() : paths::from_utf8(local);
}

void check_for_cmd(const std::string& path) {
    if (path.find_first_of("\"%^&|<>") != std::string::npos) throw std::invalid_argument("unsupported character in '" + path + "'");
}

std::string fetch(http::Client& client) {
    http::Request request;
    request.url = kReleaseUrl;
    request.connect_timeout_s = request.read_timeout_s = kTimeoutS;
    request.max_response_bytes = kMaxDownloadBytes;
    try {
        http::Response response = client.send(request);
        response.raise_for_status();
        return std::move(response.body);
    } catch (const http::Error& e) {
        if (e.kind == http::ErrorKind::TooLarge) throw BadDownload("download is larger than expected");
        throw;
    }
}

}  // namespace

const char* const kSettings =
    "# Written by EyeTrackVR. Delete this file to use Quad-Views-Foveated's defaults.\n"
    "# A larger sharp area, so small gaze errors don't show at its edge.\n"
    "horizontal_focus_section=0.45\n"
    "vertical_focus_section=0.45\n";

bool installed(const Registry& registry, const FileExists& exists) { return find_copies(registry, exists).on; }

std::string disabled_manifest(const Registry& registry, const FileExists& exists) {
    const Copies found = find_copies(registry, exists);
    return found.on ? "" : found.off;
}

fs::path settings_path() { return local_app_data() / "Quad-Views-Foveated" / "settings.cfg"; }

SettingsOwner settings_owner(const fs::path& path) {
    std::error_code ec;
    if (fs::status(path, ec).type() == fs::file_type::not_found) return SettingsOwner::None;
    try {
        return paths::read_file(path).rfind(kSettingsMarker, 0) == 0 ? SettingsOwner::Ours : SettingsOwner::User;
    } catch (const fs::filesystem_error&) {
        return SettingsOwner::User;  // can't read it: treat it as theirs
    }
}

bool apply_settings(bool replace_users, const fs::path& path) {
    if (!replace_users && settings_owner(path) == SettingsOwner::User) return false;
    try {
        fs::create_directories(path.parent_path());
        paths::atomic_write(path, kSettings);
    } catch (const fs::filesystem_error& e) {
        logger.warning("Quad-Views-Foveated settings not written ({})", e.what());
        return false;
    }
    logger.info("Quad-Views-Foveated settings written to {}", paths::to_utf8(path));
    return true;
}

fs::path download_dir() { return local_app_data() / "EyeTrackVR" / "Quad-Views-Foveated"; }

fs::path download(const fs::path& target, http::Client& client, const std::string& sha256) {
    const fs::path path = target / fmt::format("Quad-Views-Foveated-{}.msi", kVersion);
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) {
        try {
            if (sha256_file(path) == sha256) return path;  // from an earlier setup that stopped at the Windows prompt
        } catch (const fs::filesystem_error&) {
            // unreadable: download it again
        }
    }
    const std::string data = fetch(client);
    if (const std::string digest = sha256_hex(data); digest != sha256) throw BadDownload("checksum " + digest);
    fs::create_directories(target);
    paths::atomic_write(path, data);
    return path;
}

std::string install_command(const fs::path& msi) {
    const std::string source = path_text::native_text(msi);
    check_for_cmd(source);
    return fmt::format(R"(start "" /wait msiexec.exe /i "{}" /qn /norestart)", source);
}

std::string enable_command(const std::string& manifest) {
    check_for_cmd(manifest);
    return fmt::format(R"(reg.exe add "HKLM\{}" /v "{}" /t REG_DWORD /d 0 /f /reg:64)", kLayersKey, manifest);
}

}  // namespace etvr::quad_views
