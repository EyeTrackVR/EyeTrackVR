// Which release is offered, and that only an installer matching it is kept
#include <fstream>

#include <nlohmann/json.hpp>

#include "contrib/updater.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"

using namespace etvr;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

const std::string kInstaller(20000, 'M');
const std::string kBase(updater::kDownloadPrefix);

json release(const std::string& name, bool prerelease = false, bool draft = false) {
    std::string tag = name;
    for (char& c : tag) c = c == ' ' ? '-' : c;
    const std::string file = "EyeTrackVR-Setup-" + tag.substr(tag.find('-') + 1) + ".exe";
    return {{"name", name},
            {"tag_name", tag},
            {"prerelease", prerelease},
            {"draft", draft},
            {"html_url", "https://github.com/EyeTrackVR/EyeTrackVR/releases/tag/" + tag},
            {"body", "What's new\n"},
            {"assets",
             {{{"name", "SHA256SUMS.txt"}, {"browser_download_url", kBase + tag + "/SHA256SUMS.txt"}, {"size", 212}},
              {{"name", file},
               {"browser_download_url", kBase + tag + "/" + file},
               {"size", kInstaller.size()},
               {"digest", "sha256:" + sha256_hex(kInstaller)}}}}};
}

json releases() {
    return {release("EyeTrackApp 0.3.0 BETA 12", true),
            release("EyeTrackApp 0.3.0 BETA 13", true, true),  // not published yet
            release("EyeTrackApp 0.3.0 BETA 11", true),
            release("EyeTrackApp 0.2.5"),
            {{"name", "nightly"}, {"assets", nullptr}},
            {{"name", "v2.0 BETA 14"}, {"tag_name", "v2.0-BETA-14"}, {"prerelease", true}},  // the earlier app
            "junk"};
}

std::string offered(const json& list, const char* installed, bool prereleases, const char* skipped = "") {
    const auto update = updater::pick_update(list, installed, prereleases, skipped);
    return update ? update->version : "";
}

// Answers with one body, in pieces when they are taken as they come
struct FakeClient final : http::Client {
    std::string body;
    int status = 200;
    bool offline = false;
    http::Request last;
    http::Response send(const http::Request& request) override {
        last = request;
        if (offline) throw http::Error(http::ErrorKind::HostNotFound, "no network");
        http::Response response;
        response.status = status;
        if (!request.on_data) response.body = body;
        else if (response.ok())
            for (size_t i = 0; i < body.size(); i += 4096) request.on_data(std::string_view(body).substr(i, 4096));
        return response;
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { return nullptr; }
};

bool empty(const fs::path& folder) { return fs::directory_iterator(folder) == fs::directory_iterator(); }

}  // namespace

TEST_CASE("the newest published release of the user's channel is offered") {
    CHECK(offered(releases(), "EyeTrackApp 0.2.4", false) == "EyeTrackApp 0.2.5");
    CHECK(offered(releases(), "EyeTrackApp 0.2.5", false) == "");
    CHECK(offered(releases(), "EyeTrackApp 0.3.0 BETA 12", true) == "");
    CHECK(offered(releases(), "EyeTrackApp 0.3.0 BETA 10", true, "EyeTrackApp 0.3.0 BETA 12") == "");
    CHECK(offered(releases(), "EyeTrackApp 0.3.0 BETA 10", true, "EyeTrackApp 0.3.0 BETA 11") == "EyeTrackApp 0.3.0 BETA 12");
    const json hotfix = json::array({release("EyeTrackApp 0.3.0 BETA 5.1", true)});
    CHECK(offered(hotfix, "EyeTrackApp 0.3.0 BETA 5", true) == "EyeTrackApp 0.3.0 BETA 5.1");

    const auto update = updater::pick_update(releases(), "EyeTrackApp 0.3.0 BETA 10", true);
    REQUIRE(update);
    CHECK(update->prerelease);
    CHECK(update->notes == "What's new");
    CHECK(update->page_url == "https://github.com/EyeTrackVR/EyeTrackVR/releases/tag/EyeTrackApp-0.3.0-BETA-12");
    CHECK(update->installer_name == "EyeTrackVR-Setup-0.3.0-BETA-12.exe");
    CHECK(update->installer_size == 20000);
    CHECK(update->installer_sha256 == sha256_hex(kInstaller));
}

TEST_CASE("a check asks GitHub, and someone on a pre-release keeps getting them") {
    CHECK(updater::include_prereleases("EyeTrackApp 0.3.0 BETA 11", false));
    CHECK_FALSE(updater::include_prereleases("EyeTrackApp 0.3.0", false));
    CHECK(updater::include_prereleases("EyeTrackApp 0.3.0", true));

    FakeClient github;
    github.body = releases().dump();
    CHECK(updater::check("EyeTrackApp 0.3.0 BETA 11", false, "", github)->version == "EyeTrackApp 0.3.0 BETA 12");
    CHECK(github.last.url == updater::kReleasesApi);
    json final_out = releases();
    final_out.push_back(release("EyeTrackApp 0.3.0"));
    github.body = final_out.dump();
    CHECK(updater::check("EyeTrackApp 0.3.0 BETA 12", false, "", github)->version == "EyeTrackApp 0.3.0");

    for (const char* body : {R"({"message": "API rate limit exceeded"})", "\"text\"", "null", "<html>"}) {
        github.body = body;
        CHECK_THROWS_AS(updater::check("EyeTrackApp 0.3.0", false, "", github), std::runtime_error);
    }
    github.status = 403;
    CHECK_THROWS_AS(updater::check("EyeTrackApp 0.3.0", false, "", github), http::Error);
}

TEST_CASE("an installer needs this repository and a checksum") {
    json elsewhere = release("EyeTrackApp 0.4.0"), no_digest = elsewhere;
    elsewhere["assets"][1]["browser_download_url"] = "https://example.com/EyeTrackVR-Setup-0.4.0.exe";
    no_digest["assets"][1].erase("digest");
    for (const json& bad : {elsewhere, no_digest}) {
        const auto update = updater::pick_update(json::array({bad}), "EyeTrackApp 0.3.0", false);
        REQUIRE(update);
        CHECK(update->installer_url.empty());
        CHECK_FALSE(update->installable());
        CHECK_FALSE(update->page_url.empty());
        FakeClient client;
        CHECK_THROWS_AS(updater::download_installer(*update, "unused", {}, nullptr, client), updater::UpdateError);
        CHECK(client.last.url.empty());
    }
}

TEST_CASE("a download is kept only when it matches the release") {
    const private_files::TempDir temp("etvr-updates-");
    const fs::path folder = temp.path() / "updates";
    fs::create_directories(folder);
    std::ofstream(folder / "EyeTrackVR-Setup-old.exe") << "earlier download";
    const updater::Update update = *updater::pick_update(json::array({release("EyeTrackApp 0.4.0")}), "EyeTrackApp 0.3.0", false);
    FakeClient client;
    client.body = kInstaller;
    std::pair<int64_t, int64_t> last;
    const fs::path file =
        updater::download_installer(update, folder, [&](int64_t done, int64_t total) { last = {done, total}; }, nullptr, client);
    CHECK(paths::read_file(file) == kInstaller);
    CHECK(std::distance(fs::directory_iterator(folder), fs::directory_iterator()) == 1);
    CHECK(last == std::pair<int64_t, int64_t>{20000, 20000});

    std::string changed = kInstaller;
    changed.back() = '!';
    for (const std::string& bad : {changed, kInstaller.substr(10), kInstaller + "extra"}) {
        client.body = bad;
        CHECK_THROWS_AS(updater::download_installer(update, folder, {}, nullptr, client), updater::UpdateError);
        CHECK(empty(folder));
    }

    client.body = kInstaller;
    Event cancel;
    const auto cancel_it = [&](int64_t, int64_t) { cancel.set(); };
    CHECK_THROWS_AS(updater::download_installer(update, folder, cancel_it, &cancel, client), updater::Cancelled);
    CHECK(empty(folder));
    client.status = 404;
    CHECK_THROWS_AS(updater::download_installer(update, folder, {}, nullptr, client), updater::UpdateError);
    client.offline = true;
    CHECK_THROWS_WITH_AS(updater::download_installer(update, folder, {}, nullptr, client), "no network", updater::UpdateError);
    CHECK(empty(folder));
}
