#include "vr/dfr_setup.hpp"

#include <fmt/format.h>

#include <map>
#include <thread>

#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "platform/sha256.hpp"
#include "platform/shell.hpp"
#include "platform/zip.hpp"
#include "vr/dfr.hpp"
#include "vr/foveation_support.hpp"
#include "vr/openvr_service.hpp"
#include "vr/path_text.hpp"
#include "vr/quad_views.hpp"

namespace etvr::dfr_setup {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("dfr_setup");

Deps complete(Deps d) {
    if (!d.download) {
        d.download = [] {
            const fs::path target = install_dir();
            download_tool(target);
            return target;
        };
    }
    if (!d.install) {
        d.install = [](const fs::path& tool_dir, const fs::path& msi, const std::string& disabled) {
            return install_elevated(tool_dir, msi, disabled);
        };
    }
    if (!d.system_files_installed) d.system_files_installed = [](const fs::path& tool_dir) { return dfr::system_files_installed(tool_dir); };
    if (!d.system_files_present) d.system_files_present = [] { return dfr::system_files_present(); };
    if (!d.steamvr_running) d.steamvr_running = vrserver_running;
    if (!d.steamvr_installed) d.steamvr_installed = foveation_support::steamvr_installed;
    if (!d.quad_views_installed) d.quad_views_installed = [] { return quad_views::installed(); };
    if (!d.quad_views_disabled) d.quad_views_disabled = [] { return quad_views::disabled_manifest(); };
    if (!d.download_quad_views) d.download_quad_views = [] { return quad_views::download(); };
    return d;
}

}  // namespace

const char* failure_key(Failure failure) {
    switch (failure) {
        case Failure::DownloadFailed: return "download_failed";
        case Failure::BadDownload: return "bad_download";
        case Failure::WriteFailed: return "write_failed";
        case Failure::SteamVrRunning: return "steamvr_running";
        case Failure::SystemFilesFailed: return "system_files_failed";
    }
    return "";
}

SetupError::SetupError(Failure reason, const std::string& detail)
    : std::runtime_error(detail.empty() ? failure_key(reason) : std::string(failure_key(reason)) + ": " + detail), reason(reason) {}

fs::path install_dir() {
    const std::string local = paths::env("LOCALAPPDATA");
    return (local.empty() ? paths::home_dir() : paths::from_utf8(local)) / "EyeTrackVR" / "PimaxMagic4All";
}

void extract_tool(std::string_view archive, const fs::path& target) {
    std::vector<std::string> contents;
    try {
        zip::Reader bundle(zip::Reader::InMemory{archive});
        std::map<std::string, const zip::Entry*> members;  // by lower-case file name, the first of each
        for (const zip::Entry& entry : bundle.entries()) {
            if (!entry.directory && entry.size <= kMaxFileBytes) members.try_emplace(path_text::lower(path_text::windows_name(entry.name)), &entry);
        }
        std::string missing;
        std::vector<const zip::Entry*> wanted;
        for (const char* name : dfr::kToolFiles) {
            const auto found = members.find(path_text::lower(name));
            if (found != members.end()) {
                wanted.push_back(found->second);
            } else {
                missing += (missing.empty() ? "" : ", ") + std::string(name);
            }
        }
        if (!missing.empty()) throw SetupError(Failure::BadDownload, "archive lacks " + missing);
        for (const zip::Entry* entry : wanted) {
            std::string& data = contents.emplace_back();
            bundle.read(*entry, [&](std::string_view block) { data += block; });
        }
    } catch (const zip::Error& e) {
        throw SetupError(Failure::BadDownload, e.what());
    }
    try {
        fs::create_directories(target);
        for (size_t i = 0; i < contents.size(); ++i) paths::atomic_write(target / dfr::kToolFiles[i], contents[i]);
    } catch (const fs::filesystem_error& e) {
        throw SetupError(Failure::WriteFailed, e.what());
    }
}

void download_tool(const fs::path& target, http::Client& client, const std::string& sha256) {
    http::Request request;
    request.url = kReleaseUrl;
    request.connect_timeout_s = request.read_timeout_s = kTimeoutS;
    request.max_response_bytes = kMaxDownloadBytes;
    std::string archive;
    try {
        http::Response response = client.send(request);
        response.raise_for_status();
        archive = std::move(response.body);
    } catch (const http::Error& e) {
        throw SetupError(Failure::DownloadFailed, e.what());
    }
    if (const std::string digest = sha256_hex(archive); digest != sha256) throw SetupError(Failure::BadDownload, "checksum " + digest);
    extract_tool(archive, target);
    logger.info("DFR: PimaxMagic4All installed in {}", path_text::native_text(target));
}

bool install_elevated(const fs::path& tool_dir, const fs::path& msi, const std::string& disabled_manifest, const RunElevated& run_elevated) {
    std::vector<std::string> commands;
    // False when the path has a character cmd.exe would act on
    const auto add = [&](const char* what, const auto& command) {
        try {
            commands.push_back(command());
            return true;
        } catch (const std::invalid_argument& e) {
            logger.warning("DFR: cannot {} ({})", what, e.what());
            return false;
        }
    };
    if (!tool_dir.empty() && !add("install the system files", [&] { return dfr::system_files_copy(tool_dir); })) return false;
    if (!msi.empty()) add("install Quad-Views-Foveated", [&] { return quad_views::install_command(msi); });
    if (!disabled_manifest.empty()) add("switch Quad-Views-Foveated on", [&] { return quad_views::enable_command(disabled_manifest); });
    if (!commands.empty()) {
        const unsigned timeout_ms = msi.empty() ? 60'000 : 180'000;  // the MSI can take a while
        const std::string arguments = dfr::cmd_arguments(commands);
        run_elevated ? run_elevated(arguments, timeout_ms) : shell::run_elevated(arguments, timeout_ms);
    }
    return tool_dir.empty() || dfr::system_files_installed(tool_dir);
}

fs::path run(const fs::path& chosen_dir, const std::function<void(Step)>& progress, const Deps& given) {
    const Deps deps = complete(given);
    const auto report = [&](Step step) {
        if (progress) progress(step);
    };
    const bool pimax = deps.steamvr_installed();
    fs::path tool_dir = pimax ? chosen_dir : fs::path();
    if (pimax && !dfr::tool_missing_files(tool_dir).empty()) {
        report(Step::Download);
        tool_dir = deps.download();
    }
    fs::path msi;
    std::string disabled;
    if (!deps.quad_views_installed()) {
        disabled = deps.quad_views_disabled();
        if (!disabled.empty()) {
            logger.info("DFR: Quad-Views-Foveated is installed but its OpenXR layer is off; switching it on");
        } else {
            report(Step::DownloadQuadViews);
            try {
                msi = deps.download_quad_views();
            } catch (const std::exception& e) {
                logger.warning("DFR: Quad-Views-Foveated could not be downloaded ({})", e.what());
                const bool bad = dynamic_cast<const quad_views::BadDownload*>(&e) != nullptr;
                if (!pimax) throw SetupError(bad ? Failure::BadDownload : Failure::DownloadFailed, e.what());
            }
        }
    }
    const bool need_system_files = pimax && !deps.system_files_installed(tool_dir);
    if (need_system_files && deps.system_files_present() && deps.steamvr_running()) throw SetupError(Failure::SteamVrRunning);
    const bool quad_views_step = !msi.empty() || !disabled.empty();
    if (need_system_files || quad_views_step) {
        report(Step::SystemFiles);
        const bool done = deps.install(need_system_files ? tool_dir : fs::path(), msi, disabled);
        if (!done && need_system_files) throw SetupError(Failure::SystemFilesFailed);
    }
    if (quad_views_step) {
        const bool added = deps.quad_views_installed();
        logger.info("DFR: Quad-Views-Foveated {}", added ? "ready" : "not set up");
        if (!pimax && !added) throw SetupError(Failure::SystemFilesFailed);  // the prompt was declined, or the MSI failed
    }
    return tool_dir;
}

void run_detached(const char* thread, const char* task, const Run& run, const fs::path& tool_dir, const std::weak_ptr<int>& owner,
                  const std::function<void(Step)>& progress, const std::function<void(const fs::path& tool_dir)>& done,
                  const std::function<void(Failure)>& failed) {
    std::thread([=] {
        log::set_thread_name(thread);
        const auto tell = [&](std::function<void()> what) {
            ui_thread::post([owner, what = std::move(what)] {
                if (!owner.expired()) what();
            });
        };
        Failure failure = Failure::DownloadFailed;
        try {
            const fs::path installed = run(tool_dir, [&](Step step) { tell([=] { progress(step); }); });
            return tell([=] { done(installed); });
        } catch (const SetupError& e) {
            failure = e.reason;
        } catch (const std::exception& e) {
            logger.error("{} failed: {}", task, e.what());
        }
        tell([=] { failed(failure); });
    }).detach();
}

void finish(DfrController& controller, const fs::path& tool_dir) {
    // An incomplete chosen folder would hide the downloaded copy
    if (!tool_dir.empty() && path_text::native_key(controller.tool_dir()) != path_text::native_key(tool_dir)) {
        controller.set_tool_dir("");
    } else {
        controller.recheck_setup();
    }
}

}  // namespace etvr::dfr_setup
