// Preparing, uploading and withdrawing encrypted contributions and bug reports (contributions/client.py)
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "contrib/bundles.hpp"
#include "contrib/errors.hpp"
#include "contrib/notice.hpp"
#include "core/paths.hpp"
#include "core/sync.hpp"
#include "platform/file_lock.hpp"
#include "platform/http.hpp"

namespace etvr::contrib {

inline constexpr const char* kService = "https://etvr-dataset-sync-staging.beauldb.workers.dev";
inline constexpr int kProtocol = 3;
inline constexpr const char* kLogsFolder = "logs-";  // how names of folders for a report's logs begin, in directory()
inline constexpr int64_t kMaxPayload = 256ll * 1024 * 1024;  // bytes, before and after encryption
// The age recipients this release vouches for; empty for a service it doesn't know. The service never chooses the key
std::vector<std::string> pinned_recipients(std::string_view service);

// ---- What the service answers ----

// Its machine-readable error codes. Only these ever select a text; the service's own text is never shown
bool is_quota_code(std::string_view code);
// Translated at the time of the call. kind chooses the recording's or the bug report's wording
std::string quota_message(std::string_view code, Kind kind);

// An answer that is not 2xx. what() is the translated text for it
class ServiceError : public Error {
public:
    explicit ServiceError(int status, std::string code = "");
    int status;
    std::string code;  // a quota code, else ""
};

struct ServiceConfig {
    bool enabled = false;      // collection is open
    int64_t chunk_bytes = 0;
    std::map<Kind, int64_t> max_bytes;  // of the ciphertext; Dataset is always there
    std::map<Kind, Terms> terms;        // as published. A kind the service leaves out is missing
    std::string quota_full;             // the quota code that is used up now, else ""
    std::string issue_quota_full;
};
// Throws Error for limits out of bounds, another protocol, or recipients that are not exactly the given ones
ServiceConfig parse_service_config(const Json& answer, const std::vector<std::string>& recipients);

// ---- Receipts ----

// The private record of one submission, <id>.json. withdrawal_token is a capability: never show or log it
struct Receipt {
    int schema = 3;  // 2: from before protocol 3, which can still resume a started upload or withdraw
    std::string api;  // the service's origin
    std::string id;   // 32 hex digits
    std::string withdrawal_token;
    Kind kind = Kind::Dataset;
    bool consent = true;
    std::string prepared;  // local date, "2026-10-20"
    std::string terms_version;
    std::string terms_sha256;
    int64_t size = 0;  // of the ciphertext
    std::string sha256;
    int64_t chunk_bytes = 0;
    std::vector<std::string> chunks;  // the SHA-256 of each
    // "prepared", "uploading", "pending", "approved", "rejected", "withdrawn" or "cancelled"; "" when missing.
    // The service's words are kept as they are
    std::string state;
    std::optional<std::string> hmd;
    Json other = Json::object();  // fields this release doesn't know, written back
};
// Throws Error unless this is a valid receipt for that service
Receipt parse_receipt(const Json& data, std::string_view service);
Json to_json(const Receipt& receipt);
// "pending", "approved", "rejected", "withdrawn" and "cancelled": nothing is left to upload
bool is_finished(std::string_view state);
// Writes it owner-only and whole. Throws Error inside a Git checkout or over a symlink, else filesystem_error
void save_receipt(const paths::fs::path& path, const Receipt& receipt);

// %LOCALAPPDATA%, ~/Library/Application Support or $XDG_DATA_HOME, read on each call, then EyeTrackVR/contributions
// and EyeTrackVR/issue-reports: bug reports live apart from dataset contributions
paths::fs::path receipt_home();
paths::fs::path issue_home();

// The service address without a trailing slash. Throws Error unless it is a bare https origin (http only on loopback)
std::string service_origin(std::string_view address);

// ---- The client ----

// A text for the user, and bytes done of total (0, 0: no measure). Called on the calling thread, often
using ProgressCallback = std::function<void(const std::string& text, int64_t done, int64_t total)>;
// A single-use human verification token for a service. Blocks. Throws Paused or Error (verify_in_app)
using Verifier = std::function<std::string(const std::string& service, const Event& cancel, const ProgressCallback& progress)>;
// Whether the user accepts these newer terms. Blocks
using ConsentRequest = std::function<bool(const Terms& terms)>;

// All methods block, on disk or network, and may be called from any thread, but hold exclusive() around prepare, resume and
// withdraw. Besides what each names they throw http::Error without a connection and filesystem_error.
// cancel: looked at during all long work and requests; it ends them with Paused
class ContributionClient {
public:
    struct Options {
        std::string service = kService;
        paths::fs::path directory;            // for receipts and ciphertext; empty: receipt_home()
        std::vector<std::string> recipients;  // empty: pinned_recipients(service)
        http::Client* http = nullptr;         // nullptr: http::default_client(). Must outlive the client
        double retry_delay_s = 1.0;           // before a chunk's second try, doubled for the third
    };

    // Makes the private directory. Throws Error for a bad service address or a directory in a Git checkout
    explicit ContributionClient(Options options);
    ContributionClient() : ContributionClient(Options{}) {}
    ContributionClient(const ContributionClient&) = delete;

    const std::string& service() const { return service_; }
    const paths::fs::path& directory() const { return directory_; }

    // Keeps other operations, of other app instances too, out until it is destroyed. Never waits: throws Error when one runs.
    // Also deletes what an operation that a crash ended has left unencrypted
    [[nodiscard]] std::unique_ptr<FileLock> exclusive();

    ServiceConfig config(const Event* cancel = nullptr);

    // Both throw Error for an ID that is not one
    paths::fs::path receipt_path(std::string_view sid) const;
    paths::fs::path payload_path(std::string_view sid) const;
    Receipt read(std::string_view sid) const;
    // The valid ones, newest first. Unreadable files are left out
    std::vector<Receipt> receipts() const;

    // Bundle, check and encrypt a recording, or a report with its logs (redacted here). Nothing is sent. Returns the ID.
    // agreed: the terms the user accepted, which must be the current ones. Throw Error or Paused and then leave nothing
    std::string prepare(const paths::fs::path& capture_zip, std::string_view hmd, const Terms& agreed, const Event& cancel,
                        const ProgressCallback& progress);
    std::string prepare_issue(std::string_view description, const std::vector<paths::fs::path>& logs, const Terms& agreed,
                              const Event& cancel, const ProgressCallback& progress);

    // Uploads what the service doesn't have yet, or only learns the status of a finished one. verify is needed once per
    // submission, consent only if the terms changed since. Returns the new state; the ciphertext is deleted once it arrived.
    // Throws Error (ServiceError among them) or Paused; the upload can then be resumed
    std::string resume(std::string_view sid, const Verifier& verify, const ConsentRequest& consent, const Event& cancel,
                       const ProgressCallback& progress);
    // Returns "withdrawn", or "cancelled" for a preparation the service never heard of. The ciphertext is deleted once the
    // service confirmed; the receipt stays
    std::string withdraw(std::string_view sid, const Event* cancel = nullptr);

    // A backup of the receipt anywhere outside Git. Throws Error or filesystem_error
    void export_receipt(std::string_view sid, const paths::fs::path& destination) const;
    // Takes a backup of up to 32 KiB in and returns its ID. Throws Error when invalid or already here
    std::string import_receipt(const paths::fs::path& source);

private:
    struct Call;
    Json request(const Call& call);
    std::string seal(Kind kind, const Terms& agreed, const std::optional<std::string>& hmd, const Event& cancel,
                     const ProgressCallback& progress,
                     const std::function<void(const paths::fs::path& bundle, const std::string& submission)>& build);

    std::string service_;
    paths::fs::path directory_;
    std::vector<std::string> recipients_;
    http::Client& http_;
    const double retry_delay_s_;
};

}  // namespace etvr::contrib
