// Allowlisted packaging, untrusted-archive validation and best-effort log redaction (contributions/bundles.py).
// Shared rules with ETVR-Dataset-Sync, whose maintainer tools run the same checks after decryption.
// Everything here is pure or works on the given files only: any thread. Archive functions block while they read
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "contrib/errors.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"

namespace etvr::contrib {

inline constexpr const char* kSubmissionSchema = "etvr-submission-v1";
inline constexpr const char* kCaptureSchema = "etvr-capture-v1";
inline constexpr uint64_t kMaxUnpacked = 2ull * 1024 * 1024 * 1024;  // bytes
inline constexpr int kMaxMembers = 10000;
inline constexpr int kMaxHmd = 160;           // characters (code points)
inline constexpr int kMaxFrameSide = 4096;    // pixels
inline constexpr int kMaxDescription = 20000;  // characters (code points)
inline constexpr int kMaxIssueLogs = 10;
inline constexpr uint64_t kMaxIssueBytes = 8ull * 1024 * 1024;  // description and logs before encryption

enum class Kind { Dataset, Issue };
const char* kind_name(Kind kind);  // "dataset", "issue"
std::optional<Kind> parse_kind(std::string_view name);

// The headset description as one visible NFC line: control and separator characters become spaces, format and other
// C* characters go, runs of spaces collapse. Throws Error when nothing is left, or for more than kMaxHmd characters
std::string clean_hmd(std::string_view utf8);

// A file name the recorder produces: full-session video, timestamps or numbered PNG
bool is_capture_member(std::string_view name);

// The encrypted binding between a bundle, its submission ID and the consent it was made under, as
// json.dumps(sort_keys=True, ensure_ascii=False). hmd is required for a dataset and ignored for an issue. Throws Error
std::string submission_record(std::string_view sid, Kind kind, std::string_view terms_version, std::string_view terms_sha256,
                              std::optional<std::string_view> hmd = std::nullopt);
// Throw Error unless value has exactly the allowed fields with allowed values
void check_submission(const Json& value);
void check_manifest(const Json& value);

// Called every now and then during long work. What it throws ends the work
using Checkpoint = std::function<void()>;

// Flattens a capture ZIP into a new ZIP of allowlisted members. submission is a submission_record(). Throws Error (corrupt
// archives included) or filesystem_error and may then leave an incomplete destination
void dataset_bundle(const paths::fs::path& source, const paths::fs::path& destination, std::string_view submission,
                    const Checkpoint& check = {});
// submission.json, the redacted description.txt, and the redacted UTF-8 logs as log-1.txt and up. Throws like the above
void issue_bundle(std::string_view description, const std::vector<paths::fs::path>& logs, const paths::fs::path& destination,
                  std::string_view submission);

struct EyeSummary {
    int frames = 0;
    std::vector<std::array<int, 2>> frame_sizes;  // width, height; each size once
    int videos = 0;
    uint64_t video_bytes = 0;
    bool timestamps = false;
};
struct BundleSummary {
    Kind kind = Kind::Dataset;
    int members = 0;
    uint64_t unpacked = 0;
    Json submission;
    Json manifest;                          // null for an issue
    std::map<std::string, EyeSummary> eyes;  // "Left", "Right"; empty for an issue
};
// Validates a decrypted bundle as hostile input without extracting files. Throws Error for anything out of the ordinary
BundleSummary inspect_bundle(const paths::fs::path& path, Kind kind, const Checkpoint& check = {});

// Text without home folders, credentials, IP and e-mail addresses and AWS keys. Logs are megabytes long: time is linear in
// the size, with no recursion (so not std::regex)
std::string redact(std::string_view text);

}  // namespace etvr::contrib
