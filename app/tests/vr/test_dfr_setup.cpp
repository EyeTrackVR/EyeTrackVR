// The one-step setup of foveated rendering in games
#include <nlohmann/json.hpp>

#include "doctest.h"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"
#include "platform/zip.hpp"
#include "vr/dfr.hpp"
#include "vr/dfr_setup.hpp"
#include "vr/quad_views.hpp"

using namespace etvr;
using namespace etvr::dfr_setup;
namespace fs = std::filesystem;
using private_files::TempDir;

namespace {

struct Server : http::Client {
    std::string body;
    std::optional<http::ErrorKind> error;
    http::Request last;
    http::Response send(const http::Request& request) override {
        last = request;
        if (error) throw http::Error(*error, "failed");
        return {200, {}, body};
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { return nullptr; }
};

std::string release(const fs::path& folder, size_t files = std::size(dfr::kToolFiles)) {
    zip::Writer bundle(folder / "release.zip");
    for (size_t i = 0; i < files; ++i) bundle.add(std::string("PimaxMagic4All/") + dfr::kToolFiles[i], std::string("bin ") + dfr::kToolFiles[i]);
    bundle.add("PimaxMagic4All/DFR-UI.exe", "not needed");
    bundle.add("../escape.dll", "zip slip");
    bundle.finish();
    return paths::read_file(folder / "release.zip");
}

template <class Work>
std::optional<Failure> failure_of(const Work& work) {
    try {
        work();
    } catch (const SetupError& e) {
        return e.reason;
    }
    return std::nullopt;
}

// A PC for run(): what is there, and what was done
struct Pc {
    TempDir tmp{"etvr-setup-"};
    fs::path tool = tmp.path() / "tool", missing = tmp.path() / "missing", msi = tmp.path() / "qv.msi";
    bool steamvr_installed = true, steamvr_running = false, files_present = false, files_ok = false, quad_views = false;
    bool accepted = true;  // the Windows prompt
    std::string disabled;
    std::vector<Step> steps;
    std::vector<std::tuple<fs::path, fs::path, std::string>> installs;
    Deps deps;

    Pc() {
        fs::create_directories(tool);
        for (const char* name : dfr::kToolFiles) paths::atomic_write(tool / name, "x");
        deps.download = [this] { return tool; };
        deps.install = [this](const fs::path& tool_dir, const fs::path& installer, const std::string& manifest) {
            installs.emplace_back(tool_dir, installer, manifest);
            if (!accepted) return tool_dir.empty();
            files_ok = files_ok || !tool_dir.empty();
            quad_views = quad_views || !installer.empty() || !manifest.empty();
            return true;
        };
        deps.system_files_installed = [this](const fs::path&) { return files_ok; };
        deps.system_files_present = [this] { return files_present; };
        deps.steamvr_running = [this] { return steamvr_running; };
        deps.steamvr_installed = [this] { return steamvr_installed; };
        deps.quad_views_installed = [this] { return quad_views; };
        deps.quad_views_disabled = [this] { return disabled; };
        deps.download_quad_views = [this] { return msi; };
    }
    fs::path setup(const fs::path& chosen) {
        steps.clear();
        installs.clear();
        return run(chosen, [this](Step step) { steps.push_back(step); }, deps);
    }
};
using Steps = std::vector<Step>;

}  // namespace

TEST_CASE("the download is checked before anything is unpacked, and only what is needed is") {
    const TempDir tmp("etvr-setup-");
    const fs::path target = tmp.path() / "a" / "tool";
    Server server;
    server.body = release(tmp.path());
    CHECK(failure_of([&] { download_tool(target, server); }) == Failure::BadDownload);
    CHECK_FALSE(fs::exists(target));

    download_tool(target, server, sha256_hex(server.body));
    CHECK(server.last.url == kReleaseUrl);
    CHECK(server.last.max_response_bytes == kMaxDownloadBytes);
    CHECK(dfr::tool_missing_files(target).empty());
    CHECK(std::distance(fs::directory_iterator(target), fs::directory_iterator()) == 4);
    CHECK(paths::read_file(target / "VarjoLib.dll") == "bin VarjoLib.dll");
    CHECK_FALSE(fs::exists(tmp.path() / "a" / "escape.dll"));

    server.error = http::ErrorKind::HostNotFound;
    CHECK(failure_of([&] { download_tool(target, server); }) == Failure::DownloadFailed);
    paths::atomic_write(tmp.path() / "file", "");
    CHECK(failure_of([&] { extract_tool(server.body, tmp.path() / "file" / "tool"); }) == Failure::WriteFailed);
}

TEST_CASE("an archive without the tool is refused") {
    const TempDir tmp("etvr-setup-");
    const std::string archive = release(tmp.path(), 2);
    CHECK(failure_of([&] { extract_tool(archive, tmp.path() / "tool"); }) == Failure::BadDownload);
    CHECK(failure_of([&] { extract_tool("not a zip", tmp.path() / "tool"); }) == Failure::BadDownload);
    CHECK_FALSE(fs::exists(tmp.path() / "tool"));
}

TEST_CASE("setup does what is missing, with one Windows prompt for everything") {
    Pc pc;
    CHECK(pc.setup(pc.missing) == pc.tool);
    CHECK(pc.steps == Steps{Step::Download, Step::DownloadQuadViews, Step::SystemFiles});
    REQUIRE(pc.installs.size() == 1);
    CHECK(pc.installs[0] == std::tuple(pc.tool, pc.msi, std::string()));
    CHECK(pc.setup(pc.tool) == pc.tool);
    CHECK(pc.steps.empty());
    pc.quad_views = false;
    pc.setup(pc.tool);
    CHECK(pc.installs[0] == std::tuple(fs::path(), pc.msi, std::string()));

    pc.files_ok = pc.quad_views = false;
    pc.steamvr_running = true;  // nothing can hold the DLLs before the first install
    CHECK(pc.setup(pc.tool) == pc.tool);
    pc.files_ok = false;
    pc.files_present = true;
    CHECK(failure_of([&] { pc.setup(pc.tool); }) == Failure::SteamVrRunning);
    pc.steamvr_running = pc.accepted = false;
    CHECK(failure_of([&] { pc.setup(pc.tool); }) == Failure::SystemFilesFailed);
}

TEST_CASE("Quad-Views-Foveated alone fails the setup only without SteamVR") {
    Pc pc;
    pc.deps.download_quad_views = []() -> fs::path { throw http::Error(http::ErrorKind::Other, "offline"); };
    CHECK(pc.setup(pc.tool) == pc.tool);
    CHECK(pc.installs[0] == std::tuple(pc.tool, fs::path(), std::string()));

    pc.steamvr_installed = false;
    CHECK(failure_of([&] { pc.setup(pc.tool); }) == Failure::DownloadFailed);
    pc.deps.download_quad_views = []() -> fs::path { throw quad_views::BadDownload("checksum"); };
    CHECK(failure_of([&] { pc.setup(pc.tool); }) == Failure::BadDownload);
    pc.deps.download_quad_views = [&] { return pc.msi; };
    pc.accepted = false;
    CHECK(failure_of([&] { pc.setup(pc.tool); }) == Failure::SystemFilesFailed);
    pc.accepted = true;
    CHECK(pc.setup(pc.tool).empty());  // no games there for PimaxMagic4All
    CHECK(pc.steps == Steps{Step::DownloadQuadViews, Step::SystemFiles});
    CHECK(pc.installs[0] == std::tuple(fs::path(), pc.msi, std::string()));

    pc.quad_views = false;
    pc.disabled = "C:\\qv\\openxr-api-layer.json";  // installed but switched off: the MSI would leave it so
    CHECK(pc.setup(pc.tool).empty());
    CHECK(pc.steps == Steps{Step::SystemFiles});
    CHECK(pc.installs[0] == std::tuple(fs::path(), fs::path(), pc.disabled));
}

TEST_CASE("the elevated step runs only what was asked for") {
    std::vector<std::string> ran;
    const auto elevated = [&](const std::string& arguments, unsigned) {
        ran.push_back(arguments);
        return true;
    };
    const std::string manifest = "C:\\Program Files\\OpenXR-Quad-Views-Foveated\\openxr-api-layer.json";
    CHECK(install_elevated({}, {}, manifest, elevated));
    CHECK(ran == std::vector<std::string>{"/d /s /c \"(reg.exe add \"HKLM\\SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit\" /v \"" + manifest +
                                          "\" /t REG_DWORD /d 0 /f /reg:64)\""});
    ran.clear();
    CHECK_FALSE(install_elevated("a&b", {}, manifest, elevated));  // cmd.exe would act on it
    CHECK(install_elevated({}, "a&b.msi", "", elevated));
    CHECK(ran.empty());
}

TEST_CASE("the downloaded copy replaces an incomplete chosen folder") {
    Pc pc;
    ConfigStore config(pc.tmp.path());
    DfrDeps deps;
    deps.registry = nullptr;
    deps.supported = deps.steamvr_running = [] { return false; };
    DfrController controller(config, deps);
    config.update({{"gui_dfr_tool_dir", paths::to_utf8(pc.missing)}});
    finish(controller, {});  // nothing was set up
    CHECK(controller.tool_dir() == pc.missing);
    finish(controller, pc.missing);
    CHECK(controller.tool_dir() == pc.missing);
    finish(controller, pc.tool);
    CHECK(config.get()->settings.gui_dfr_tool_dir.empty());
}
