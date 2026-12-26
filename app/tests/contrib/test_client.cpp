// Preparing, uploading and withdrawing against a service on this computer
#include "age_decrypt.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "doctest.h"
#include "fake_service.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"

using namespace etvr;
using namespace etvr::contrib;
using namespace capture_test;
namespace fs = etvr::paths::fs;

namespace {

const Verifier kNoVerify = [](const std::string&, const Event&, const ProgressCallback&) -> std::string {
    FAIL("unexpected verification");
    return "";
};
const Verifier kVerify = [](const std::string&, const Event&, const ProgressCallback&) { return "in-app-token"; };
const ConsentRequest kNoConsent = [](const Terms&) {
    FAIL("unexpected question about the terms");
    return false;
};
const ProgressCallback kQuiet = [](const std::string&, int64_t, int64_t) {};

template <class Failure, class Work> std::string message(Work work) {
    try {
        work();
    } catch (const Failure& e) {
        return e.what();
    }
    return "(nothing thrown)";
}
bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

struct Setup {
    private_files::TempDir folder{"etvr-client-"};
    FakeService service;
    ContributionClient client{service.client_options(folder.path() / "private")};
    fs::path capture = folder.path() / "capture.zip";
    Event cancel;
    const std::string pixels = frame();

    Setup() {
        i18n::init("en");
        write_zip(capture, {{"capture_manifest.json", kManifest}, {kFrameName, pixels}});
    }
    std::string prepare() { return client.prepare(capture, "Free typed HMD", service.terms(), cancel, kQuiet); }
    std::string upload(const std::string& sid, const Verifier& verify = kVerify, const ConsentRequest& consent = kNoConsent,
                       const ProgressCallback& progress = kQuiet) {
        return client.resume(sid, verify, consent, cancel, progress);
    }
    void intercept(std::function<std::optional<FakeService::Answer>(const FakeService::Seen&)> with) {
        std::lock_guard lock(service.mutex);
        service.intercept = std::move(with);
    }
    std::string decrypt(const std::string& sid) { return age_test::decrypt(paths::read_file(client.payload_path(sid)), kIdentity); }
};

}  // namespace

TEST_CASE_FIXTURE(Setup, "a prepared recording is sealed with its consent, and its receipt says how") {
    const std::string sid = prepare();
    const Receipt receipt = client.read(sid);
    CHECK(receipt.state == "prepared");
    CHECK(receipt.hmd == "Free typed HMD");
    CHECK(receipt.terms_sha256 == sha256_hex("18+ private test notice"));
    CHECK(receipt.withdrawal_token.size() == 43);
    CHECK(receipt.prepared.size() == 10);

    const fs::path bundle = folder.path() / "opened.zip";
    paths::atomic_write(bundle, decrypt(sid));
    CHECK(read_zip(bundle).at(kFrameName) == pixels);
    const Json expected = {{"schema", "etvr-submission-v1"}, {"id", sid}, {"kind", "dataset"}, {"hmd", "Free typed HMD"},
                           {"terms_version", receipt.terms_version}, {"terms_sha256", receipt.terms_sha256}};
    CHECK(inspect_bundle(bundle, Kind::Dataset).submission == expected);
    // Nothing but these two files, and only the user can read them
    size_t files = 0;
    for (const auto& entry : fs::directory_iterator(client.directory())) {
        ++files;
        if (!os::kIsWindows) CHECK((entry.status().permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    }
    CHECK(files == 2);
    CHECK(service.count("POST", "") == 0);
}

TEST_CASE_FIXTURE(Setup, "an interrupted upload goes on where it stopped, without a new verification") {
    const std::string sid = prepare();
    const Receipt receipt = client.read(sid);
    intercept([](const FakeService::Seen& request) -> std::optional<FakeService::Answer> {
        if (request.method == "PUT" && contains(request.path, "/chunks/1")) return FakeService::Answer{0, {}, ""};
        return std::nullopt;
    });
    std::vector<std::pair<int64_t, int64_t>> progress;
    const ProgressCallback record = [&](const std::string&, int64_t done, int64_t total) { progress.emplace_back(done, total); };
    CHECK_THROWS_AS(upload(sid, kVerify, kNoConsent, record), http::Error);
    CHECK(service.count("PUT", "/chunks/0") == 1);
    CHECK(service.count("PUT", "/chunks/1") == 3);
    CHECK(client.read(sid).state == "uploading");
    CHECK(sha256_file(client.payload_path(sid)) == receipt.sha256);

    intercept({});
    CHECK(upload(sid, kNoVerify, kNoConsent, record) == "pending");
    CHECK(service.count("PUT", "/chunks/0") == 1);
    CHECK_FALSE(fs::exists(client.payload_path(sid)));
    CHECK(client.read(sid).state == "pending");
    CHECK(progress.back() == std::pair(receipt.size, receipt.size));
    CHECK(std::is_sorted(progress.begin() + 1, progress.begin() + 3));

    std::string received;
    for (const auto& [part, data] : service.submissions.at(sid).chunks) received += data;
    CHECK(sha256_hex(received) == receipt.sha256);
    CHECK(service.submissions.at(sid).record["challenge"] == "in-app-token");
    for (const FakeService::Seen& request : service.seen) {
        CHECK_FALSE(contains(request.path, receipt.withdrawal_token));
        CHECK(request.token == (request.path == "/v1/config" ? "" : receipt.withdrawal_token));
        if (request.method == "POST") CHECK_FALSE(contains(request.body, "Free typed"));
    }
    // A finished one only learns its status
    service.submissions.at(sid).status = "approved";
    CHECK(upload(sid, kNoVerify) == "approved");
}

TEST_CASE_FIXTURE(Setup, "a passing server error is retried, a refusal is not") {
    const std::string sid = prepare();
    int failures = 0;
    intercept([&](const FakeService::Seen& request) -> std::optional<FakeService::Answer> {
        if (request.method == "PUT" && failures++ < 2) return FakeService::Answer{503, {}, ""};
        return std::nullopt;
    });
    CHECK(upload(sid) == "pending");

    const std::string other = prepare();
    intercept([](const FakeService::Seen& request) -> std::optional<FakeService::Answer> {
        if (request.method == "PUT") return FakeService::Answer{429, {{"code", "chunk_attempts"}}, ""};
        return std::nullopt;
    });
    const size_t before = service.count("PUT", "");
    CHECK(contains(message<ServiceError>([&] { upload(other); }), "failed too many times"));
    CHECK(service.count("PUT", "") == before + 1);
}

TEST_CASE_FIXTURE(Setup, "the service cannot choose the encryption key") {
    const std::string attacker = "age1nvpq3esls93mpg6q9l7hwtwz050dl9stz99x5sfecdanpa3ftdtqmw7cyj";
    for (const Json& advertised : {Json::array({attacker}), Json::array({kRecipient, attacker}), Json::array(),
                                   Json::array({kRecipient, 1}), Json()}) {
        service.config["recipients"] = advertised;
        CHECK(contains(message<Error>([&] { prepare(); }), "cannot verify"));
    }
    service.config["recipients"] = {kRecipient};
    service.config["protocol"] = 2;
    CHECK(contains(message<Error>([&] { client.config(); }), "cannot verify"));
    service.config["protocol"] = 3;
    CHECK(client.config().enabled);
    // An address that this release doesn't know can never get an upload
    auto options = service.client_options(folder.path() / "private");
    options.recipients.clear();
    CHECK(contains(message<Error>([&] { ContributionClient(options).config(); }), "cannot verify"));
    CHECK(client.receipts().empty());
}

TEST_CASE_FIXTURE(Setup, "configurations out of bounds are refused") {
    const Json good = service.config;
    const auto refusal = [&](const char* field, const Json& value) {
        Json bad = good;
        bad[field] = value;
        return message<Error>([&] { parse_service_config(bad, {kRecipient}); });
    };
    const std::string invalid = "Invalid contribution service configuration";
    CHECK(refusal("chunk_bytes", 1023) == invalid);
    CHECK(refusal("chunk_bytes", 8192.0) == invalid);
    CHECK(refusal("max_bytes", {{"dataset", 0}}) == invalid);
    CHECK(refusal("max_bytes", {{"dataset", 256 * 1024 * 1024 + 1}}) == invalid);
    CHECK(refusal("max_bytes", nullptr) == invalid);
    Json full = good;
    full["quota_full"] = "daily_quota";
    full["issue_quota_full"] = "<script>";
    const ServiceConfig config = parse_service_config(full, {kRecipient});
    CHECK(config.quota_full == "daily_quota");
    CHECK(config.issue_quota_full.empty());
    CHECK(config.terms.at(Kind::Issue).version == "issue-test");
}

TEST_CASE_FIXTURE(Setup, "nothing is prepared without the current terms, an open collection and a clean capture") {
    CHECK(contains(message<Error>([&] { client.prepare(capture, "HMD", {"old", "old"}, cancel, kQuiet); }), "terms changed"));
    CHECK(contains(message<Error>([&] { client.prepare(capture, "", service.terms(), cancel, kQuiet); }), "HMD"));
    service.config["enabled"] = false;
    CHECK(contains(message<Error>([&] { prepare(); }), "closed"));
    service.config["enabled"] = true;
    service.config["max_bytes"]["dataset"] = 1000;
    CHECK(contains(message<Error>([&] { prepare(); }), "recording exceeds"));
    service.config["max_bytes"]["dataset"] = 131072;
    write_zip(capture, {{"capture_manifest.json", kManifest}, {kFrameName, "not a png"}});
    CHECK(contains(message<Error>([&] { prepare(); }), "Invalid PNG"));
    cancel.set();
    CHECK_THROWS_AS(prepare(), Paused);
    CHECK(fs::is_empty(client.directory()));
}

TEST_CASE_FIXTURE(Setup, "newer terms are asked about before a prepared upload starts") {
    const std::string sid = prepare();
    service.config["terms"]["dataset"] = {{"version", "dataset-new"}, {"text", "newer"}};
    CHECK(contains(message<Paused>([&] { upload(sid, kNoVerify, [](const Terms&) { return false; }); }), "not accepted"));
    CHECK(client.read(sid).terms_version == "dataset-test");
    Terms asked;
    CHECK(upload(sid, kVerify, [&](const Terms& terms) {
              asked = terms;
              return true;
          }) == "pending");
    CHECK(asked == Terms{"dataset-new", "newer"});
    CHECK(client.read(sid).terms_version == "dataset-new");
    CHECK(service.submissions.at(sid).record["terms_sha256"] == sha256_hex("newer"));
}

TEST_CASE_FIXTURE(Setup, "a pause keeps everything, a changed payload is refused") {
    const std::string sid = prepare();
    cancel.set();
    CHECK_THROWS_AS(upload(sid), Paused);
    cancel.clear();
    // Also in the middle of a chunk
    CHECK_THROWS_AS(upload(sid, kVerify, kNoConsent, [this](const std::string&, int64_t done, int64_t) {
                        if (done > 0) cancel.set();
                    }),
                    Paused);
    CHECK(fs::exists(client.payload_path(sid)));
    cancel.clear();
    paths::atomic_write(client.payload_path(sid), "tampered");
    CHECK(contains(message<Error>([&] { upload(sid); }), "missing or modified"));
    CHECK(client.read(sid).withdrawal_token.size() == 43);
}

TEST_CASE_FIXTURE(Setup, "a pause ends a request that gets no answer") {
    net::TcpListener silent;
    auto options = service.client_options(folder.path() / "private");
    options.service = "http://127.0.0.1:" + std::to_string(silent.port());
    ContributionClient waiting(options);
    std::thread pause([this] {
        sleep_s(0.1);
        cancel.set();
    });
    const double start = now_s();
    CHECK_THROWS_AS(waiting.config(&cancel), Paused);
    CHECK(now_s() - start < 3);
    pause.join();
}

TEST_CASE_FIXTURE(Setup, "receipts of older releases withdraw but start no upload") {
    const std::string sid = prepare();
    Receipt receipt = client.read(sid);
    receipt.schema = 2;
    save_receipt(client.receipt_path(sid), receipt);
    CHECK(contains(message<Error>([&] { upload(sid); }), "older EyeTrackVR"));
    CHECK(client.withdraw(sid) == "cancelled");
    CHECK_FALSE(fs::exists(client.payload_path(sid)));
    CHECK(client.withdraw(sid) == "cancelled");
}

TEST_CASE_FIXTURE(Setup, "a withdrawal is confirmed before the payload goes") {
    const std::string sid = prepare();
    intercept([](const FakeService::Seen&) { return FakeService::Answer{0, {}, ""}; });
    CHECK_THROWS_AS(client.withdraw(sid), http::Error);
    CHECK(fs::exists(client.payload_path(sid)));
    CHECK(client.read(sid).state == "prepared");
    intercept({});
    upload(sid);
    CHECK(client.withdraw(sid) == "withdrawn");
    CHECK(client.read(sid).state == "withdrawn");
    CHECK(client.read(sid).withdrawal_token.size() == 43);
    // One the service has lost is not taken for one it never had
    service.submissions.clear();
    CHECK_THROWS_AS(client.withdraw(sid), ServiceError);
}

TEST_CASE_FIXTURE(Setup, "receipts can't send the token elsewhere, and keep what a newer release wrote") {
    const std::string sid = prepare();
    const Json good = to_json(client.read(sid));
    const auto refused = [&](const char* field, const Json& value) {
        Json bad = good;
        bad[field] = value;
        return message<Error>([&] { parse_receipt(bad, client.service()); }) == "Invalid private contribution receipt";
    };
    CHECK(refused("api", "https://attacker.example"));
    CHECK(refused("schema", 4));
    CHECK(refused("id", "x"));
    CHECK(refused("withdrawal_token", std::string(42, 'a')));
    CHECK(refused("size", 0));
    CHECK(refused("size", good["size"].get<double>()));
    CHECK(refused("chunk_bytes", 100));
    CHECK(refused("chunks", Json::array()));
    CHECK_THROWS_AS(parse_receipt(Json::array(), client.service()), Error);

    Json extended = good;
    extended["future"] = {{"a", 1}};
    CHECK(to_json(parse_receipt(extended, client.service())) == extended);

    // Unreadable files are left out of the list, which starts with the newest
    Json older = good;
    older["id"] = std::string(32, 'f');
    older["prepared"] = "2020-01-01";
    save_receipt(client.receipt_path(std::string(32, 'f')), parse_receipt(older, client.service()));
    paths::atomic_write(client.directory() / (std::string(32, 'e') + ".json"), "{");
    save_receipt(client.receipt_path(std::string(32, 'd')), client.read(sid));  // under another's name
    const std::vector<Receipt> receipts = client.receipts();
    REQUIRE(receipts.size() == 2);
    CHECK(receipts[0].id == sid);
    CHECK(receipts[1].prepared == "2020-01-01");
}

TEST_CASE_FIXTURE(Setup, "receipts are backed up and restored, but never in a Git checkout") {
    const std::string sid = prepare();
    const fs::path backup = folder.path() / "backup.json", repository = folder.path() / "repository";
    client.export_receipt(sid, backup);
    CHECK_THROWS_AS(client.import_receipt(backup), Error);  // it is here already
    ContributionClient other(service.client_options(folder.path() / "other"));
    CHECK(other.import_receipt(backup) == sid);
    CHECK(to_json(other.read(sid)) == to_json(client.read(sid)));
    CHECK(contains(message<Error>([&] { other.resume(sid, kVerify, kNoConsent, cancel, kQuiet); }), "missing or modified"));

    fs::create_directories(repository / ".git");
    CHECK(contains(message<Error>([&] { client.export_receipt(sid, repository / "backup.json"); }), "outside Git"));
    CHECK(contains(message<Error>([&] { ContributionClient(service.client_options(repository / "private")); }), "outside Git"));
    if (!os::kIsWindows) {
        fs::create_symlink(folder.path() / "elsewhere", folder.path() / "link.json");
        CHECK_THROWS_AS(client.export_receipt(sid, folder.path() / "link.json"), Error);
    }
    paths::atomic_write(backup, std::string(32769, ' '));
    CHECK_THROWS_AS(other.import_receipt(backup), Error);
}

TEST_CASE_FIXTURE(Setup, "refusals show the app's own words, and redirects are not followed") {
    const std::pair<Json, const char*> refusals[] = {{"daily_quota", "Today's upload limit"},
                                                     {"network_quota", "Your network"},
                                                     {"lifetime_quota", "full for now"},
                                                     {"<script>", "upload limit has been reached"},
                                                     {nullptr, "upload limit has been reached"}};
    for (const auto& [code, expected] : refusals) {
        intercept([code = code](const FakeService::Seen&) {
            return FakeService::Answer{429, {{"error", "server text is never shown"}, {"code", code}}, ""};
        });
        const std::string text = message<ServiceError>([&] { client.config(); });
        CHECK(contains(text, expected));
        CHECK(contains(text, "prohurtz on Discord"));
        CHECK_FALSE(contains(text, "server text"));
    }
    intercept([this](const FakeService::Seen&) { return FakeService::Answer{302, {}, service.address() + "/elsewhere"}; });
    CHECK(contains(message<ServiceError>([&] { client.config(); }), "HTTP 302"));
    CHECK(service.count("GET", "/elsewhere") == 0);
}

TEST_CASE_FIXTURE(Setup, "a bug report is redacted, sealed and refused in its own words") {
    const fs::path log = folder.path() / "app.log";
    paths::atomic_write(log, "ERROR crash at C:\\Users\\alice\\EyeTrackVR from 192.168.1.20 mail bob@example.com\n");
    const std::string sid = client.prepare_issue("Tracking froze after 5 minutes", {log}, service.terms("issue"), cancel, kQuiet);
    const Receipt receipt = client.read(sid);
    CHECK(receipt.kind == Kind::Issue);
    CHECK_FALSE(receipt.hmd);
    const fs::path bundle = folder.path() / "opened.zip";
    paths::atomic_write(bundle, decrypt(sid));
    const auto members = read_zip(bundle);
    CHECK(members.at("description.txt") == "Tracking froze after 5 minutes");
    CHECK(members.at("log-1.txt") == "ERROR crash at <HOME>\\EyeTrackVR from <IP> mail <EMAIL>\n");
    CHECK(inspect_bundle(bundle, Kind::Issue).submission["terms_version"] == "issue-test");

    intercept([](const FakeService::Seen& request) -> std::optional<FakeService::Answer> {
        if (request.method == "POST") return FakeService::Answer{429, {{"code", "network_quota"}}, ""};
        return std::nullopt;
    });
    CHECK(message<Error>([&] { upload(sid); }) == tr("contributions_service.issue_quota_network"));
    paths::atomic_write(log, random_bytes(1'000'000));
    CHECK_THROWS_AS(client.prepare_issue("x", {log}, service.terms("issue"), cancel, kQuiet), Error);
    service.config["max_bytes"].erase("issue");
    CHECK_THROWS_AS(client.prepare_issue("x", {}, service.terms("issue"), cancel, kQuiet), Error);
}

TEST_CASE_FIXTURE(Setup, "one operation at a time, across instances") {
    ContributionClient other(service.client_options(folder.path() / "private"));
    auto lock = client.exclusive();
    CHECK(contains(message<Error>([&] { (void)other.exclusive(); }), "Another contribution operation"));
    lock.reset();
    CHECK(other.exclusive());
}

TEST_CASE_FIXTURE(Setup, "what a crash left unencrypted goes with the next operation, receipts and payloads stay") {
    const fs::path private_folder = folder.path() / "private";
    const std::string sid = prepare();
    for (const char* name : {"prepare-abc", "logs-abc"}) {
        fs::create_directory(private_folder / name);
        paths::atomic_write(private_folder / name / "dataset.zip", "plain");
    }
    CHECK(client.exclusive());
    CHECK_FALSE(fs::exists(private_folder / "prepare-abc"));
    CHECK_FALSE(fs::exists(private_folder / "logs-abc"));
    CHECK(fs::exists(client.payload_path(sid)));
    CHECK(client.receipts().size() == 1);
}

TEST_CASE("the service address is a bare https origin, or http on this computer") {
    CHECK(service_origin("https://verify.example/") == "https://verify.example");
    CHECK(service_origin("http://127.0.0.1:80") == "http://127.0.0.1:80");
    CHECK(service_origin("http://[::1]:80") == "http://[::1]:80");
    for (const char* bad : {"http://verify.example", "https://a@verify.example", "https://verify.example/x", "https://verify.example?x=1",
                            "https://verify.example/#x", "ftp://127.0.0.1", "verify.example", "https://", ""})
        CHECK_THROWS_AS(service_origin(bad), Error);
    CHECK(service_origin(kService) == kService);
    CHECK(pinned_recipients(kService).size() == 1);
    CHECK(pinned_recipients("https://verify.example").empty());
}

TEST_CASE("bug reports are kept apart from contributions") {
    CHECK(issue_home().parent_path() == receipt_home().parent_path());
    CHECK(issue_home() != receipt_home());
}
