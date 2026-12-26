// Packing, checking and encrypting submissions, alone and against files made by the Python release (golden/contrib_core.py)
#include <limits>

#include "age_decrypt.hpp"
#include "capture_zip.hpp"
#include "contrib/age.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::contrib;
using namespace capture_test;
namespace fs = etvr::paths::fs;

namespace {

const fs::path kFixtures = fs::path(ETVR_FIXTURES) / "contrib";
const std::string kId(32, 'a'), kSha(64, 'b');

const Json& golden() {
    static const Json data = golden_json("contrib/archives.json");
    return data;
}
std::string dataset_submission() { return submission_record(kId, Kind::Dataset, "terms", kSha, "Valve Index"); }
std::string issue_submission() { return submission_record(kId, Kind::Issue, "terms", kSha); }

// The message of the Error work throws, or "" when it doesn't
template <class Work> std::string refusal(Work work) {
    try {
        work();
    } catch (const Error& e) {
        return e.what();
    }
    return "";
}
bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST_CASE("age: what is encrypted decrypts to the same bytes, at every chunk boundary") {
    CHECK(age::is_recipient(kRecipient));
    const private_files::TempDir folder("etvr-age-");
    const fs::path plain = folder.path() / "plain", sealed = folder.path() / "sealed";
    for (const size_t size : {0, 1, 65535, 65536, 65537, 131072, 300000}) {
        const std::string data = random_bytes(size);
        paths::atomic_write(plain, data);
        age::encrypt_file(plain, sealed, {"age1nvpq3esls93mpg6q9l7hwtwz050dl9stz99x5sfecdanpa3ftdtqmw7cyj", kRecipient});
        INFO(size);
        CHECK(age_test::decrypt(paths::read_file(sealed), kIdentity) == data);
    }
    CHECK_THROWS_AS(age::encrypt_file(plain, sealed, {}), std::invalid_argument);
    CHECK_THROWS_AS(age::encrypt_file(plain, sealed, {"age1nvpq"}), std::invalid_argument);
    CHECK_THROWS_AS(age::encrypt_file(folder.path() / "missing", sealed, {kRecipient}), fs::filesystem_error);
}

TEST_CASE("age: a recipient with one wrong character is refused") {
    std::string recipient = kRecipient;
    for (size_t i = 0; i < recipient.size(); ++i) {
        std::string wrong = recipient;
        wrong[i] = wrong[i] == 'q' ? 'p' : 'q';
        CHECK_FALSE(age::is_recipient(wrong));
    }
    CHECK_FALSE(age::is_recipient(""));
    CHECK_FALSE(age::is_recipient(recipient + "q"));
}

TEST_CASE("the Python release's encrypted dataset is opened and accepted") {
    CHECK(age_test::decrypt(paths::read_file(kFixtures / "dataset.zip.age"), kIdentity) == paths::read_file(kFixtures / "dataset.zip"));
    const BundleSummary summary = inspect_bundle(kFixtures / "dataset.zip", Kind::Dataset);
    CHECK(summary.members == golden()["members"]);
    CHECK(summary.unpacked == golden()["unpacked"]);
    CHECK(summary.submission == Json::parse(golden()["submission"].get<std::string>()));
    for (const auto& [name, eye] : golden()["eyes"].items()) {
        const EyeSummary& found = summary.eyes.at(name);
        CHECK(found.frames == eye["frames"]);
        CHECK(Json(found.frame_sizes) == eye["frame_sizes"]);
        CHECK(found.videos == eye["videos"]);
        CHECK(found.video_bytes == eye["video_bytes"]);
        CHECK(found.timestamps == eye["timestamps"]);
    }
    CHECK(inspect_bundle(kFixtures / "issue.zip", Kind::Issue).members == 3);
}

TEST_CASE("the same capture and report become the same members as in the Python release") {
    const private_files::TempDir folder("etvr-bundle-");
    const fs::path bundle = folder.path() / "bundle.zip", log = folder.path() / "app.log";
    std::string sha;
    for (int i = 0; i < 32; ++i) sha += "ab";
    const std::string submission =
        submission_record("0123456789abcdef0123456789abcdef", Kind::Dataset, "dataset-test", sha, "Bigscreen Beyond ✓ 2e");
    CHECK(submission == golden()["submission"].get<std::string>());
    dataset_bundle(kFixtures / "capture.zip", bundle, submission);
    CHECK(read_zip(bundle) == read_zip(kFixtures / "dataset.zip"));

    paths::atomic_write(log, "at 192.168.1.20\r\ntoken=abc\rend ü\n");
    issue_bundle("Froze on /home/alice", {log}, bundle, golden()["issue_submission"].get<std::string>());
    CHECK(read_zip(bundle) == read_zip(kFixtures / "issue.zip"));
}

TEST_CASE("a long recording is repacked whole, and a damaged one is refused") {
    const private_files::TempDir folder("etvr-bundle-");
    const fs::path source = folder.path() / "capture.zip", bundle = folder.path() / "bundle.zip";
    const std::string video = "RIFF" + std::string(4, '\0') + "AVI " + random_bytes(9'000'000);
    write_zip(source, {{"capture_manifest.json", kManifest}, {"v6_Abc123456_full_session_Left.avi", video}});
    dataset_bundle(source, bundle, dataset_submission());
    CHECK(read_zip(bundle).at("v6_Abc123456_full_session_Left.avi") == video);
    CHECK(inspect_bundle(bundle, Kind::Dataset).eyes.at("Left").video_bytes == video.size());

    std::string bytes = paths::read_file(source);
    bytes[bytes.size() / 2] ^= 1;
    paths::atomic_write(source, bytes);
    CHECK(refusal([&] { dataset_bundle(source, bundle, dataset_submission()); }) == "Corrupt or unsupported archive");
    CHECK(refusal([&] { inspect_bundle(source, Kind::Dataset); }) == "Corrupt or unsupported archive");
    CHECK_THROWS_AS(dataset_bundle(folder.path() / "missing.zip", bundle, dataset_submission()), fs::filesystem_error);
}

TEST_CASE("work on a long recording can be ended in the middle") {
    const private_files::TempDir folder("etvr-bundle-");
    const fs::path source = folder.path() / "capture.zip", bundle = folder.path() / "bundle.zip";
    const std::string video = "RIFF" + std::string(4, '\0') + "AVI " + random_bytes(9'000'000);
    write_zip(source, {{"capture_manifest.json", kManifest}, {"v6_Abc123456_full_session_Left.avi", video}});
    int calls = 0;
    const Checkpoint pause = [&calls] {
        if (++calls == 5) throw Paused("paused");
    };
    CHECK_THROWS_AS(dataset_bundle(source, bundle, dataset_submission(), pause), Paused);
    dataset_bundle(source, bundle, dataset_submission());
    calls = 0;
    CHECK_THROWS_AS(inspect_bundle(bundle, Kind::Dataset, pause), Paused);
    calls = 0;
    CHECK_THROWS_AS(age::encrypt_file(bundle, folder.path() / "sealed", {kRecipient}, pause), Paused);
}

TEST_CASE("captures with anything unexpected are refused") {
    const private_files::TempDir folder("etvr-bundle-");
    const fs::path source = folder.path() / "capture.zip", bundle = folder.path() / "bundle.zip";
    const std::pair<Members, const char*> captures[] = {
        {{}, "exceeds safe"},
        {{{kFrameName, frame()}}, "manifest is required"},
        {{{"capture_manifest.json", "{"}}, "Invalid JSON"},
        {{{"capture_manifest.json", kManifest}, {"notes.txt", "x"}}, "Unrecognized capture member: 'notes.txt'"},
        {{{"capture_manifest.json", kManifest}, {std::string("../") + kFrameName, "x"}}, "Unsafe archive path"},
        {{{"capture_manifest.json", kManifest}, {std::string("C:\\x\\") + kFrameName, "x"}}, "Unsafe archive path"},
        {{{std::string("a/") + kFrameName, "x"}, {std::string("b\\") + kFrameName, "x"}}, "Duplicate archive member"},
    };
    for (const auto& [members, expected] : captures) {
        write_zip(source, members);
        INFO(expected);
        CHECK(contains(refusal([&] { dataset_bundle(source, bundle, dataset_submission()); }), expected));
    }
}

TEST_CASE("inspecting refuses what a maintainer's tools refuse") {
    const private_files::TempDir folder("etvr-bundle-");
    const fs::path bundle = folder.path() / "bundle.zip";
    const std::string dataset = dataset_submission(), issue = issue_submission();
    const std::string huge_side = frame(100).replace(18, 1, "\x11");
    struct Case {
        Kind kind;
        Members members;
        const char* error;
    };
    const Case cases[] = {
        {Kind::Dataset, {{"capture_manifest.json", kManifest}, {kFrameName, frame()}}, "Missing or mismatched"},
        {Kind::Dataset, {{"submission.json", issue}, {"capture_manifest.json", kManifest}, {kFrameName, frame()}}, "Missing or mismatched"},
        {Kind::Dataset, {{"submission.json", dataset}, {kFrameName, frame()}}, "manifest is required"},
        {Kind::Dataset, {{"submission.json", dataset}, {"capture_manifest.json", kManifest}}, "no frames"},
        {Kind::Dataset, {{"submission.json", dataset}, {kFrameName, "not a png"}}, "Invalid PNG frame"},
        {Kind::Dataset, {{"submission.json", dataset}, {kFrameName, huge_side}}, "Implausible frame"},
        {Kind::Dataset, {{"submission.json", dataset}, {"v6_Abc123456_full_session_Left.mp4", frame()}}, "Invalid video"},
        {Kind::Dataset, {{"submission.json", dataset}, {"v6_Abc123456_Left_timestamps.txt", "\xff"}}, "UTF-8"},
        {Kind::Dataset, {{"submission.json", dataset}, {"x/" + std::string(kFrameName), frame()}}, "Unsafe or duplicate"},
        {Kind::Dataset, {{"submission.json", dataset}, {"submission.json", dataset}}, "Unsafe or duplicate"},
        {Kind::Dataset, {{"submission.json", dataset}, {"description.txt", "x"}}, "Unexpected archive member"},
        {Kind::Dataset, {{"submission.json", std::string(70000, ' ')}}, "too large"},
        {Kind::Issue, {{"submission.json", issue}, {"log-1.txt", "x"}}, "description is required"},
        {Kind::Issue, {{"submission.json", issue}, {"description.txt", std::string("a\0b", 3)}}, "Binary data"},
        {Kind::Issue, {{"submission.json", issue}, {"description.txt", "x"}, {"log-11.txt", "x"}}, "Unexpected archive member"},
    };
    for (const Case& c : cases) {
        write_zip(bundle, c.members);
        INFO(c.error);
        CHECK(contains(refusal([&] { inspect_bundle(bundle, c.kind); }), c.error));
    }
    paths::atomic_write(bundle, "not an archive");
    CHECK(refusal([&] { inspect_bundle(bundle, Kind::Issue); }) == "Corrupt or unsupported archive");
}

TEST_CASE("reports need a description and small text logs") {
    const private_files::TempDir folder("etvr-bundle-");
    const fs::path bundle = folder.path() / "bundle.zip", log = folder.path() / "app.log";
    const auto make = [&](const std::string& description, const std::vector<fs::path>& logs) {
        return refusal([&] { issue_bundle(description, logs, bundle, issue_submission()); });
    };
    CHECK(contains(make(" \n", {}), "1 to 20000"));
    CHECK(contains(make(std::string(20001, 'x'), {}), "1 to 20000"));
    std::string umlauts;
    for (int i = 0; i < 20000; ++i) umlauts += "ü";  // characters count, not bytes
    CHECK(make(umlauts, {}) == "");
    CHECK(contains(make("x", std::vector<fs::path>(11, log)), "at most 10"));
    paths::atomic_write(log, std::string("a\0b", 3));
    CHECK(contains(make("x", {log}), "Only UTF-8"));
    paths::atomic_write(log, std::string(kMaxIssueBytes, 'x'));
    CHECK(contains(make("x", {log}), "exceeds 8 MiB"));
}

TEST_CASE("only the recorder's file names are captures") {
    for (const char* name : {"v6_NhOhvOtnI_Left_26_blinkdot_x+0.000_y+0.000.png", "v6_NhOhvOtnI_Right_31_blinkdot_x-0.412_y+0.275.png",
                             "v6_NhOhvOtnI_Left_01_gaze.png", "V12_123456789_right_timestamps.TXT", "v6_NhOhvOtnI_full_session_Left.mp4"})
        CHECK(is_capture_member(name));
    for (const char* name : {"v6_NhOhvOtnI_Left_01_../escape.png", "v6_NhOhvOtnI_Left_01_a b.png", "v6_NhOhvOtnI_Left_01_.png", "v6_short_Left_01_a.png",
                             "v6_NhOhvOtnI_Middle_01_a.png", "v6_NhOhvOtnI_full_session_Left.mkv", "v6_NhOhvOtnI_Left_01_a.png\n", ""})
        CHECK_FALSE(is_capture_member(name));
}

TEST_CASE("the manifest may hold known fields with plausible values only") {
    const auto manifest = [](const char* field, const Json& value) {
        Json data = {{"schema", "etvr-capture-v1"}, {"eyes", Json::array()}};
        data[field] = value;
        return refusal([&] { check_manifest(data); });
    };
    const Json gaze = {{"yaw", 33.5}, {"top", 20}, {"bottom", -40.0}, {"centre", 0.0}};
    const auto with = [](Json base, const char* field, const Json& value) {
        base[field] = value;
        return base;
    };
    CHECK(manifest("gaze_range_degrees", gaze) == "");
    CHECK(manifest("gaze_range_degrees", nullptr) == "");
    CHECK(refusal([&] { check_manifest({{"schema", "etvr-capture-v1"}}); }) == "");
    Json incomplete = gaze;
    incomplete.erase("centre");
    for (const Json& bad : {Json::array({33.5, 20.0, -40.0, 0.0}), with(gaze, "serial", "identifier"), incomplete, with(gaze, "yaw", "33.5"),
                            with(gaze, "yaw", true), with(gaze, "yaw", std::numeric_limits<double>::quiet_NaN()),
                            with(gaze, "top", std::numeric_limits<double>::infinity()), with(gaze, "yaw", 2.0), with(gaze, "bottom", 25.0),
                            with(gaze, "centre", 30.0)})
        CHECK(contains(manifest("gaze_range_degrees", bad), "gaze range"));

    const Json dilation = {{"target_type", "illumination_phase_only"},
                           {"backdrop_gray_8bit", {{"dim", 0}, {"bright", 255}}},
                           {"adaptation_seconds", 2.5},
                           {"frames_per_phase", 30}};
    CHECK(manifest("dilation_reference", dilation) == "");
    for (const Json& bad : {with(dilation, "frames_per_phase", 30.0), with(dilation, "adaptation_seconds", 61),
                            with(dilation, "backdrop_gray_8bit", {{"dim", 0}, {"bright", 256}}), with(dilation, "target_type", "x")})
        CHECK(manifest("dilation_reference", bad) == "Invalid dilation metadata");

    const auto eye = [](const Json& angle) { return Json::array({{{"eye", "Left"}, {"camera_rotation_degrees", angle}}}); };
    CHECK(manifest("eyes", eye(-360)) == "");
    CHECK(manifest("eyes", eye(361)) == "Unexpected eye metadata");
    CHECK(manifest("eyes", eye(true)) == "Unexpected eye metadata");
    CHECK(manifest("image_coordinate_frame", "screen") == "Unexpected coordinate frame");
    CHECK(manifest("computer", "x") == "Unexpected capture manifest fields");
}

TEST_CASE("the submission record holds exactly its fields") {
    const Json good = Json::parse(dataset_submission());
    CHECK(refusal([&] { check_submission(good); }) == "");
    const std::pair<const char*, Json> wrong[] = {{"id", std::string(32, 'A')},           {"kind", "other"},     {"schema", 1}, {"terms_version", ""},
                                                  {"terms_version", std::string(101, 'x')}, {"terms_sha256", "b"}, {"extra", 1}};
    for (const auto& [field, value] : wrong) {
        Json bad = good;
        bad[field] = value;
        CHECK(refusal([&] { check_submission(bad); }) == "Invalid submission record");
    }
    Json untidy = good;
    untidy["hmd"] = " Valve Index";
    CHECK(contains(refusal([&] { check_submission(untidy); }), "HMD"));
    CHECK(contains(refusal([&] { submission_record(kId, Kind::Dataset, "terms", kSha); }), "HMD"));
}
