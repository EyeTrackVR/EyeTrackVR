#include "doctest.h"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"
#include "vr/quad_views.hpp"

using namespace etvr;
namespace qv = quad_views;
namespace fs = std::filesystem;
using private_files::TempDir;

namespace {

const std::string kLayer = "C:\\Program Files\\OpenXR-Quad-Views-Foveated\\openxr-api-layer.json";

struct Site : http::Client {
    http::Response answer;
    std::optional<http::ErrorKind> error;
    int requests = 0;
    http::Request last;
    http::Response send(const http::Request& request) override {
        ++requests;
        last = request;
        if (error) throw http::Error(*error, "failed");
        return answer;
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { return nullptr; }
};

}  // namespace

TEST_CASE("Quad-Views-Foveated counts when registered, on and on disk") {
    MemoryRegistry registry;
    auto& layers = registry.keys[{Registry::Root::LocalMachine, "SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit"}];
    const qv::FileExists there = [](const std::string&) { return true; }, gone = [](const std::string&) { return false; };
    CHECK_FALSE(qv::installed(registry, there));
    layers = {{"C:\\x\\XR_APILAYER_EYETRACKVR_eye_gaze.json", int64_t{0}}, {kLayer, int64_t{0}}};
    CHECK(qv::installed(registry, there));
    CHECK(qv::disabled_manifest(registry, there).empty());
    CHECK_FALSE(qv::installed(registry, gone));  // uninstalled, the value left behind
    layers[1].second = int64_t{1};
    CHECK_FALSE(qv::installed(registry, there));
    CHECK(qv::disabled_manifest(registry, there) == kLayer);
    CHECK(qv::disabled_manifest(registry, gone).empty());
    layers[1].second = std::monostate{};  // not a number: off
    CHECK(qv::disabled_manifest(registry, there) == kLayer);
    layers.emplace_back("D:\\OPENXR-Quad-Views-Foveated\\openxr-api-layer.json", int64_t{0});
    CHECK(qv::installed(registry, there));
    CHECK(qv::disabled_manifest(registry, there).empty());
}

TEST_CASE("the pinned installer is downloaded once, and nothing else is kept") {
    const TempDir tmp("etvr-qv-");
    const fs::path target = tmp.path() / "a" / "b";
    Site site;
    site.answer.status = 200;
    site.answer.body = "tampered";
    const std::string good = sha256_hex("msi");
    CHECK_THROWS_AS(qv::download(target, site, good), qv::BadDownload);
    CHECK_FALSE(fs::exists(target));
    site.answer.status = 404;
    CHECK_THROWS_AS(qv::download(target, site, good), http::Error);
    site.error = http::ErrorKind::TooLarge;
    CHECK_THROWS_AS(qv::download(target, site, good), qv::BadDownload);
    site.error.reset();

    site.answer.status = 200;
    site.answer.body = "msi";
    const fs::path msi = qv::download(target, site, good);
    CHECK(site.last.url == qv::kReleaseUrl);
    CHECK(site.last.max_response_bytes == qv::kMaxDownloadBytes);
    CHECK(paths::read_file(msi) == "msi");
    CHECK(msi.filename() == "Quad-Views-Foveated-1.1.3.msi");
    const int requests = site.requests;
    CHECK(qv::download(target, site, good) == msi);
    CHECK(site.requests == requests);
    paths::atomic_write(msi, "half");  // a damaged copy is replaced
    CHECK(paths::read_file(qv::download(target, site, good)) == "msi");
}

TEST_CASE("the commands quote their path, and refuse what cmd.exe would act on") {
    CHECK(qv::install_command("/a b/q.msi").find("msiexec.exe /i \"") != std::string::npos);
    CHECK_THROWS_AS(qv::install_command("/a&b/q.msi"), std::invalid_argument);
    CHECK(qv::enable_command(kLayer) == "reg.exe add \"HKLM\\SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit\" /v \"" + kLayer +
                                            "\" /t REG_DWORD /d 0 /f /reg:64");
    CHECK_THROWS_AS(qv::enable_command("C:\\%TEMP%\\x.json"), std::invalid_argument);
}

TEST_CASE("the user's own settings are replaced only when asked") {
    const TempDir tmp("etvr-qv-");
    const fs::path file = tmp.path() / "Quad-Views-Foveated" / "settings.cfg";
    CHECK(qv::settings_owner(file) == qv::SettingsOwner::None);
    CHECK(qv::apply_settings(false, file));
    CHECK(paths::read_file(file) == qv::kSettings);
    CHECK(qv::settings_owner(file) == qv::SettingsOwner::Ours);
    CHECK(qv::apply_settings(false, file));
    paths::atomic_write(file, "# mine\n");
    CHECK(qv::settings_owner(file) == qv::SettingsOwner::User);
    CHECK_FALSE(qv::apply_settings(false, file));
    CHECK(paths::read_file(file) == "# mine\n");
    CHECK(qv::apply_settings(true, file));
    CHECK(qv::settings_owner(file) == qv::SettingsOwner::Ours);
    CHECK_FALSE(qv::apply_settings(true, file / "not-a-folder" / "settings.cfg"));
}
