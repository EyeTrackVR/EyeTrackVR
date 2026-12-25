#include "contrib/updater.hpp"

#include <algorithm>
#include <cerrno>
#include <exception>
#include <fstream>
#include <regex>
#include <system_error>

#include "core/log.hpp"
#include "core/version.hpp"
#include "core/version_compare.hpp"
#include "platform/os.hpp"
#include "platform/process.hpp"
#include "platform/sha256.hpp"
#include "platform/shell.hpp"

namespace etvr::updater {
namespace {

namespace fs = paths::fs;
using nlohmann::json;
const log::Logger logger("updater");

bool starts_with(std::string_view text, std::string_view start) { return text.substr(0, start.size()) == start; }

// The project's repository also has the releases of an earlier app
bool is_app_release(const std::string& tag) {
    static const std::regex pattern("^EyeTrackApp[ \\-]", std::regex::icase);
    return std::regex_search(tag, pattern);
}

bool is_windows_installer(const std::string& name) {
    static const std::regex pattern("EyeTrackVR-Setup-[A-Za-z0-9_.\\-]+\\.exe");
    return std::regex_match(name, pattern);
}

// "" for a field that is missing, null or not a text
std::string text(const json& object, const char* key) {
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : "";
}

bool flag(const json& object, const char* key) {
    const auto found = object.find(key);
    return found != object.end() && found->is_boolean() && found->get<bool>();
}

std::string stripped(const std::string& value) {
    constexpr const char* kSpace = " \t\n\r\f\v";
    const size_t start = value.find_first_not_of(kSpace);
    return start == std::string::npos ? "" : value.substr(start, value.find_last_not_of(kSpace) - start + 1);
}

void add_windows_installer(const json& release, Update& update) {
    const auto assets = release.find("assets");
    if (assets == release.end() || !assets->is_array()) return;
    for (const json& asset : *assets) {
        if (!asset.is_object()) continue;
        const std::string name = text(asset, "name"), url = text(asset, "browser_download_url"), digest = text(asset, "digest");
        constexpr std::string_view kSha256 = "sha256:";
        if (!is_windows_installer(name) || !starts_with(url, kDownloadPrefix) || !starts_with(digest, kSha256)) continue;
        update.installer_url = url;
        update.installer_name = name;
        const auto size = asset.find("size");
        update.installer_size = size != asset.end() && size->is_number() ? size->get<int64_t>() : 0;
        update.installer_sha256 = digest.substr(kSha256.size());
        for (char& c : update.installer_sha256)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        return;
    }
}

}  // namespace

bool Update::installable() const {
    return os::kIsWindows && kReleaseBuild && !installer_url.empty() && !installer_sha256.empty();
}

bool is_prerelease(std::string_view version) {
    const auto parsed = parse_app_version(version);
    return parsed && parsed->stage < 3;
}

bool include_prereleases(std::string_view installed, bool opted_in) { return opted_in || is_prerelease(installed); }

std::optional<Update> pick_update(const json& releases, std::string_view installed, bool prereleases, std::string_view skipped) {
    const json* best = nullptr;
    std::string best_version;
    for (const json& release : releases) {
        if (!release.is_object() || flag(release, "draft") || (flag(release, "prerelease") && !prereleases)) continue;
        // The tag is the version: early 0.3.0 betas were all named "EyeTrackApp 0.3.0"
        std::string version = text(release, "tag_name");
        if (version.empty()) version = text(release, "name");
        if (!is_app_release(version)) continue;
        std::replace(version.begin(), version.end(), '-', ' ');
        if (compare_app_versions(installed, version) != -1) continue;  // not newer, or no version at all
        if (best && compare_app_versions(best_version, version) != -1) continue;
        best = &release;
        best_version = version;
    }
    if (!best || (!skipped.empty() && compare_app_versions(skipped, best_version) == 0)) return std::nullopt;
    Update update;
    update.version = best_version;
    update.prerelease = flag(*best, "prerelease");
    update.page_url = text(*best, "html_url");
    if (update.page_url.empty()) update.page_url = kReleasesPage;
    update.notes = stripped(text(*best, "body"));
    add_windows_installer(*best, update);
    return update;
}

std::optional<Update> check(std::string_view installed, bool opted_in_prereleases, std::string_view skipped, http::Client& client) {
    http::Request request;
    request.url = kReleasesApi;
    request.headers = {{"Accept", "application/vnd.github+json"}};
    request.connect_timeout_s = 3.0;
    request.read_timeout_s = 10.0;
    const http::Response response = client.send(request);
    response.raise_for_status();
    const json releases = json::parse(response.body, nullptr, false);
    if (!releases.is_array()) throw std::runtime_error("unexpected release list");
    return pick_update(releases, installed, include_prereleases(installed, opted_in_prereleases), skipped);
}

fs::path download_dir() {
    const std::string local = paths::env("LOCALAPPDATA");
    return (local.empty() ? paths::home_dir() : paths::from_utf8(local)) / "EyeTrackVR" / "updates";
}

fs::path download_installer(const Update& update, const fs::path& target_dir, const std::function<void(int64_t, int64_t)>& progress,
                            const Event* cancel, http::Client& client) {
    if (!starts_with(update.installer_url, kDownloadPrefix) || update.installer_sha256.empty())
        throw UpdateError("this release has no verifiable installer");
    if (!is_windows_installer(update.installer_name) || update.installer_size > kMaxInstallerBytes)
        throw UpdateError("unexpected installer file");

    const fs::path target = target_dir / update.installer_name, partial = target_dir / (update.installer_name + ".part");
    std::error_code ignored;
    try {
        fs::create_directories(target_dir);
        std::vector<fs::path> earlier;  // about 200 MB each
        for (const auto& entry : fs::directory_iterator(target_dir))
            if (entry.is_regular_file(ignored)) earlier.push_back(entry.path());
        for (const fs::path& file : earlier) fs::remove(file, ignored);

        std::ofstream file(partial, std::ios::binary);
        const auto check_file = [&] {  // with the reason, such as a full disk, for the log
            if (!file) throw std::system_error(errno, std::generic_category(), paths::to_utf8(partial));
        };
        check_file();
        Sha256 digest;
        int64_t done = 0;
        http::Request request;
        request.url = update.installer_url;
        request.connect_timeout_s = 5.0;
        request.read_timeout_s = 30.0;
        request.cancel = cancel;
        request.on_data = [&](std::string_view chunk) {
            if (cancel && cancel->is_set()) throw Cancelled("cancelled");
            done += static_cast<int64_t>(chunk.size());
            if (done > std::max<int64_t>(update.installer_size, 1) || done > kMaxInstallerBytes)
                throw UpdateError("download is larger than the release lists");
            digest.update(chunk);
            file.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            check_file();
            if (progress) progress(done, update.installer_size);
        };
        client.send(request).raise_for_status();
        file.close();
        check_file();
        if (done != update.installer_size || digest.hex_digest() != update.installer_sha256)
            throw UpdateError("download does not match the published checksum");
        fs::rename(partial, target);
    } catch (const UpdateError&) {
        fs::remove(partial, ignored);
        throw;
    } catch (const http::Error& e) {
        fs::remove(partial, ignored);
        if (e.kind == http::ErrorKind::Cancelled) throw Cancelled("cancelled");
        throw UpdateError(e.what());
    } catch (const std::exception& e) {
        fs::remove(partial, ignored);
        throw UpdateError(e.what());
    }
    return target;
}

bool steamvr_running() {
    if (!os::kIsWindows) return false;
    try {
        return process::running("vrserver").value_or(false);
    } catch (const std::exception& e) {
        logger.debug("Could not check whether SteamVR is running: {}", e.what());
        return false;
    }
}

void launch_installer(const fs::path& installer) { shell::open_file(installer, kInstallerArguments); }

}  // namespace etvr::updater
