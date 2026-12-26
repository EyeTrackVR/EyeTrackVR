#include "contrib/client.hpp"

#include <fmt/format.h>
#include <sodium.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <system_error>
#include <tuple>
#include <utility>

#include "contrib/age.hpp"
#include "contrib/python_json.hpp"
#include "core/i18n.hpp"
#include "core/local_time.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/sha256.hpp"

namespace etvr::contrib {
namespace {

namespace fs = paths::fs;

constexpr int64_t kMinChunk = 1024, kMaxChunk = 8 * 1024 * 1024;
constexpr uint64_t kMaxReceiptFile = 32768;
constexpr size_t kMaxToken = 2048;
constexpr int kAttempts = 3;  // for each chunk
constexpr const char* kPrepareFolder = "prepare-";
constexpr const char* kBadConfiguration = "Invalid contribution service configuration";
constexpr const char* kBadAnswer = "Invalid contribution service answer";

struct Quota {
    std::string_view code;
    const char* dataset;
    const char* issue;
};
constexpr Quota kQuotas[] = {
    {"daily_quota", "contributions_service.quota_daily", "contributions_service.issue_quota_daily"},
    {"network_quota", "contributions_service.quota_network", "contributions_service.issue_quota_network"},
    {"lifetime_quota", "contributions_service.quota_lifetime", "contributions_service.issue_quota_lifetime"},
    {"chunk_attempts", "contributions_service.quota_chunk_attempts", "contributions_service.issue_quota_chunk_attempts"},
    {"rate_limited", "contributions_service.quota_rate_limited", "contributions_service.issue_quota_rate_limited"},
};
const Quota* find_quota(std::string_view code) {
    const auto found = std::find_if(std::begin(kQuotas), std::end(kQuotas), [&](const Quota& q) { return q.code == code; });
    return found == std::end(kQuotas) ? nullptr : found;
}

std::string status_message(int status, std::string_view code) {
    if (is_quota_code(code)) return quota_message(code, Kind::Dataset);
    switch (status) {
        case 400:
        case 401:
        case 403:
        case 404:
        case 409:
        case 413:
        case 429:
        case 503: return tr("contributions_service.http_" + std::to_string(status));
        default: return tr("contributions_service.http_other", {{"status", std::to_string(status)}});
    }
}

// ---- Fields of JSON from the service or from a receipt

const Json& field(const Json& value, const char* name) {
    static const Json kNone;
    if (!value.is_object()) return kNone;
    const auto found = value.find(name);
    return found == value.end() ? kNone : *found;
}
std::string text_field(const Json& value, const char* name) {
    const Json& found = field(value, name);
    return found.is_string() ? found.get<std::string>() : std::string();
}
// 0, which is never valid here, for anything but an integer
int64_t integer_field(const Json& value, const char* name) {
    const Json& found = field(value, name);
    if (!found.is_number_integer() || (found.is_number_unsigned() && found.get<uint64_t>() > static_cast<uint64_t>(INT64_MAX))) return 0;
    return found.get<int64_t>();
}

bool is_hex(std::string_view text, size_t size) {
    return text.size() == size && text.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
bool is_token(std::string_view text) {
    return text.size() == 43 &&
           text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == std::string_view::npos;
}

// ---- Files

fs::path outside_git(const fs::path& path) {
    const fs::path resolved = fs::weakly_canonical(fs::absolute(path));
    std::error_code ec;
    for (fs::path folder = resolved;; folder = folder.parent_path()) {
        if (fs::exists(folder / ".git", ec)) throw Error("Private receipts must be stored outside Git checkouts");
        if (folder == folder.parent_path()) return resolved;
    }
}

fs::path data_home() {
    if (os::kIsWindows) {
        const std::string local = paths::env("LOCALAPPDATA");
        return local.empty() ? paths::home_dir() / "AppData" / "Local" : paths::from_utf8(local);
    }
    if (os::kIsMac) return paths::home_dir() / "Library" / "Application Support";
    const std::string data = paths::env("XDG_DATA_HOME");
    return data.empty() ? paths::home_dir() / ".local" / "share" : paths::from_utf8(data);
}

void check_pause(const Event& cancel) {
    if (cancel.is_set()) throw Paused(tr("contributions_service.paused"));
}

struct Digests {
    int64_t size = 0;
    std::string sha256;
    std::vector<std::string> chunks;
};
Digests digests(const fs::path& path, int64_t chunk_bytes, const Event& cancel) {
    std::ifstream in(path, std::ios::binary);
    Digests out;
    Sha256 whole;
    std::vector<char> chunk(static_cast<size_t>(chunk_bytes));
    while (in) {
        check_pause(cancel);
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto size = static_cast<size_t>(in.gcount());
        if (size == 0) break;
        whole.update(chunk.data(), size);
        out.chunks.push_back(sha256_hex({chunk.data(), size}));
        out.size += static_cast<int64_t>(size);
    }
    if (!in.eof()) throw fs::filesystem_error("cannot read", path, std::make_error_code(std::errc::io_error));
    out.sha256 = whole.hex_digest();
    return out;
}

void remove_quietly(const fs::path& path) {
    std::error_code ec;
    fs::remove(path, ec);
}

// The working folders of an operation that a crash or a power cut ended: they hold the recording unencrypted
void remove_leftovers(const fs::path& directory) {
    std::error_code ec;
    std::vector<fs::path> left;
    for (fs::directory_iterator entry(directory, ec), end; !ec && entry != end; entry.increment(ec)) {
        const std::string name = paths::to_utf8(entry->path().filename());
        if (name.starts_with(kPrepareFolder) || name.starts_with(kLogsFolder)) left.push_back(entry->path());
    }
    for (const fs::path& folder : left) fs::remove_all(folder, ec);
}

Json parse_receipt_file(const fs::path& path) {
    Json data = Json::parse(paths::read_file(path), nullptr, false);
    if (data.is_discarded()) throw Error("Invalid private contribution receipt");
    return data;
}

// ---- Random identifiers

std::string random_id() {
    uint8_t bytes[16];
    randombytes_buf(bytes, sizeof bytes);
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40);  // as a UUID of version 4
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80);
    std::string out;
    for (const uint8_t byte : bytes) out += fmt::format("{:02x}", byte);
    return out;
}

std::string random_token() {
    uint8_t bytes[32];
    randombytes_buf(bytes, sizeof bytes);
    char text[sodium_base64_ENCODED_LEN(sizeof bytes, sodium_base64_VARIANT_URLSAFE_NO_PADDING)];
    return sodium_bin2base64(text, sizeof text, bytes, sizeof bytes, sodium_base64_VARIANT_URLSAFE_NO_PADDING);
}

const Terms& terms_of(const ServiceConfig& config, Kind kind) {
    const auto terms = config.terms.find(kind);
    if (terms == config.terms.end()) throw Error(kBadConfiguration);
    return terms->second;
}

}  // namespace

std::vector<std::string> pinned_recipients(std::string_view service) {
    if (service != kService) return {};
    return {"age1nvpq3esls93mpg6q9l7hwtwz050dl9stz99x5sfecdanpa3ftdtqmw7cyj"};
}

// ---- What the service answers

bool is_quota_code(std::string_view code) { return find_quota(code) != nullptr; }

std::string quota_message(std::string_view code, Kind kind) {
    const Quota* quota = find_quota(code);
    if (!quota) return "";
    return tr(kind == Kind::Dataset ? quota->dataset : quota->issue);
}

ServiceError::ServiceError(int status, std::string code)
    : Error(status_message(status, code)), status(status), code(is_quota_code(code) ? std::move(code) : "") {}

ServiceConfig parse_service_config(const Json& answer, const std::vector<std::string>& recipients) {
    ServiceConfig config;
    config.chunk_bytes = integer_field(answer, "chunk_bytes");
    for (const Kind kind : {Kind::Dataset, Kind::Issue}) {
        const int64_t limit = integer_field(field(answer, "max_bytes"), kind_name(kind));
        if (limit >= 1 && limit <= kMaxPayload) config.max_bytes[kind] = limit;
        const Json& terms = field(field(answer, "terms"), kind_name(kind));
        if (field(terms, "version").is_string() && field(terms, "text").is_string())
            config.terms[kind] = {text_field(terms, "version"), text_field(terms, "text")};
    }
    if (config.chunk_bytes < kMinChunk || config.chunk_bytes > kMaxChunk || !config.max_bytes.contains(Kind::Dataset))
        throw Error(kBadConfiguration);

    std::vector<std::string> advertised, expected = recipients;
    bool all_text = true;
    for (const Json& recipient : field(answer, "recipients")) {
        all_text = all_text && recipient.is_string();
        if (recipient.is_string()) advertised.push_back(recipient.get<std::string>());
    }
    std::sort(advertised.begin(), advertised.end());
    std::sort(expected.begin(), expected.end());
    // Never encrypt to a key this release can't vouch for, even if the service offers one
    if (integer_field(answer, "protocol") != kProtocol || expected.empty() || !all_text || !field(answer, "recipients").is_array() ||
        advertised != expected)
        throw Error(tr("contributions_service.key_unverified"));

    const Json& enabled = field(answer, "enabled");
    if (!enabled.is_boolean()) throw Error(kBadConfiguration);
    config.enabled = enabled.get<bool>();
    if (const std::string code = text_field(answer, "quota_full"); is_quota_code(code)) config.quota_full = code;
    if (const std::string code = text_field(answer, "issue_quota_full"); is_quota_code(code)) config.issue_quota_full = code;
    return config;
}

// ---- Receipts

Receipt parse_receipt(const Json& data, std::string_view service) {
    const auto refuse = [] { throw Error("Invalid private contribution receipt"); };
    if (!data.is_object()) refuse();
    Receipt receipt;
    const auto kind = parse_kind(text_field(data, "kind"));
    receipt.schema = static_cast<int>(std::clamp<int64_t>(integer_field(data, "schema"), 0, 100));
    receipt.api = text_field(data, "api");
    receipt.id = text_field(data, "id");
    receipt.withdrawal_token = text_field(data, "withdrawal_token");
    receipt.sha256 = text_field(data, "sha256");
    receipt.size = integer_field(data, "size");
    receipt.chunk_bytes = integer_field(data, "chunk_bytes");
    if ((receipt.schema != 2 && receipt.schema != 3) || !is_hex(receipt.id, 32) || receipt.api != service || !kind ||
        !is_token(receipt.withdrawal_token) || !is_hex(receipt.sha256, 64) || receipt.size < 1 || receipt.size > kMaxPayload ||
        receipt.chunk_bytes < kMinChunk || receipt.chunk_bytes > kMaxChunk)
        refuse();
    receipt.kind = *kind;
    const Json& chunks = field(data, "chunks");
    if (!chunks.is_array() || static_cast<int64_t>(chunks.size()) != (receipt.size + receipt.chunk_bytes - 1) / receipt.chunk_bytes) refuse();
    for (const Json& hash : chunks) {
        if (!hash.is_string() || !is_hex(hash.get_ref<const std::string&>(), 64)) refuse();
        receipt.chunks.push_back(hash.get<std::string>());
    }
    receipt.prepared = text_field(data, "prepared");
    receipt.terms_version = text_field(data, "terms_version");
    receipt.terms_sha256 = text_field(data, "terms_sha256");
    receipt.state = text_field(data, "state");
    if (field(data, "hmd").is_string()) receipt.hmd = text_field(data, "hmd");
    if (field(data, "consent").is_boolean()) receipt.consent = field(data, "consent").get<bool>();
    const Json known = to_json(receipt);  // before other is set, which it starts from
    receipt.other = data;
    for (const auto& [name, value] : known.items()) receipt.other.erase(name);
    return receipt;
}

Json to_json(const Receipt& receipt) {
    Json data = receipt.other;
    data["schema"] = receipt.schema;
    data["api"] = receipt.api;
    data["id"] = receipt.id;
    data["withdrawal_token"] = receipt.withdrawal_token;
    data["kind"] = kind_name(receipt.kind);
    data["consent"] = receipt.consent;
    data["prepared"] = receipt.prepared;
    data["terms_version"] = receipt.terms_version;
    data["terms_sha256"] = receipt.terms_sha256;
    data["size"] = receipt.size;
    data["sha256"] = receipt.sha256;
    data["chunk_bytes"] = receipt.chunk_bytes;
    data["chunks"] = receipt.chunks;
    if (!receipt.state.empty()) data["state"] = receipt.state;
    if (receipt.hmd) data["hmd"] = *receipt.hmd;
    return data;
}

bool is_finished(std::string_view state) {
    return state == "pending" || state == "approved" || state == "rejected" || state == "withdrawn" || state == "cancelled";
}

void save_receipt(const fs::path& path, const Receipt& receipt) {
    std::error_code ec;
    if (fs::is_symlink(path, ec)) throw Error("Unsafe receipt path");
    private_files::write_private_file(outside_git(path), python_dumps(to_json(receipt)) + "\n");
}

fs::path receipt_home() { return data_home() / "EyeTrackVR" / "contributions"; }
fs::path issue_home() { return data_home() / "EyeTrackVR" / "issue-reports"; }

std::string service_origin(std::string_view address) {
    const auto url = http::split_url(address);
    const bool local = url && url->scheme == "http" && (url->host == "127.0.0.1" || url->host == "::1");
    if (!url || (url->scheme != "https" && !local) || url->host.empty() || !url->user.empty() || !url->password.empty() ||
        (!url->path.empty() && url->path != "/") || address.find_first_of("?#") != std::string_view::npos)
        throw Error("Invalid contribution service origin");
    while (!address.empty() && address.back() == '/') address.remove_suffix(1);
    return std::string(address);
}

// ---- The client

struct ContributionClient::Call {
    const char* method;
    std::string path;
    std::string token;             // the receipt's, or ""
    std::optional<Json> json;      // the body
    std::string bytes;             // or this
    const Event* cancel = nullptr;
    std::function<void(int64_t sent)> on_upload;
};

ContributionClient::ContributionClient(Options options)
    : service_(service_origin(options.service)),
      directory_(outside_git(options.directory.empty() ? receipt_home() : options.directory)),
      recipients_(options.recipients.empty() ? pinned_recipients(service_) : std::move(options.recipients)),
      http_(options.http ? *options.http : http::default_client()),
      retry_delay_s_(options.retry_delay_s) {
    if (sodium_init() < 0) throw Error("libsodium could not start");
    private_files::make_private_directory(directory_);
}

std::unique_ptr<FileLock> ContributionClient::exclusive() {
    auto lock = std::make_unique<FileLock>();
    const fs::path file = directory_ / "operation.lock";
    switch (lock->try_lock(file)) {
        case FileLock::Result::Locked: remove_leftovers(directory_); return lock;
        case FileLock::Result::Busy: throw Error(tr("contributions_service.operation_running"));
        case FileLock::Result::Unavailable: break;
    }
    throw fs::filesystem_error("cannot lock", file, std::make_error_code(std::errc::permission_denied));
}

Json ContributionClient::request(const Call& call) {
    http::Request request;
    request.method = call.method;
    request.url = service_ + call.path;
    request.connect_timeout_s = 10;
    request.read_timeout_s = 120;
    request.follow_redirects = false;
    request.cancel = call.cancel;
    if (call.json) {
        request.set_json(*call.json);
    } else if (!call.bytes.empty()) {
        request.body = call.bytes;
        request.headers.emplace_back("Content-Type", "application/octet-stream");
    }
    if (!call.token.empty()) request.headers.emplace_back("Authorization", "Bearer " + call.token);
    if (call.on_upload) request.on_upload = [&call](uint64_t sent, uint64_t) { call.on_upload(static_cast<int64_t>(sent)); };

    http::Response response;
    try {
        response = http_.send(request);
    } catch (const http::Error& error) {
        if (error.kind == http::ErrorKind::Cancelled) throw Paused(tr("contributions_service.paused"));
        throw;
    }
    Json answer = Json::parse(response.body, nullptr, false);
    // Only the codes known here select a text
    if (!response.ok()) throw ServiceError(response.status, text_field(answer, "code"));
    if (answer.is_discarded()) throw http::Error(http::ErrorKind::Other, "the answer is not JSON");
    return answer;
}

ServiceConfig ContributionClient::config(const Event* cancel) {
    return parse_service_config(request({"GET", "/v1/config", "", {}, "", cancel, {}}), recipients_);
}

fs::path ContributionClient::receipt_path(std::string_view sid) const {
    if (!is_hex(sid, 32)) throw Error("Invalid submission ID");
    return directory_ / (std::string(sid) + ".json");
}
fs::path ContributionClient::payload_path(std::string_view sid) const {
    if (!is_hex(sid, 32)) throw Error("Invalid submission ID");
    return directory_ / (std::string(sid) + ".payload.age");
}

Receipt ContributionClient::read(std::string_view sid) const {
    Receipt receipt = parse_receipt(parse_receipt_file(receipt_path(sid)), service_);
    if (receipt.id != sid) throw Error("Receipt ID mismatch");
    return receipt;
}

std::vector<Receipt> ContributionClient::receipts() const {
    std::vector<Receipt> all;
    std::error_code ec;
    for (fs::directory_iterator entry(directory_, ec), end; !ec && entry != end; entry.increment(ec)) {
        const std::string id = paths::to_utf8(entry->path().stem());
        if (entry->path().extension() != ".json" || !is_hex(id, 32)) continue;
        try {
            all.push_back(read(id));
        } catch (const Error&) {
        } catch (const fs::filesystem_error&) {
        }
    }
    std::sort(all.begin(), all.end(), [](const Receipt& a, const Receipt& b) { return std::tie(a.prepared, a.id) > std::tie(b.prepared, b.id); });
    return all;
}

std::string ContributionClient::prepare(const fs::path& capture_zip, std::string_view hmd, const Terms& agreed, const Event& cancel,
                                        const ProgressCallback& progress) {
    const std::string cleaned = clean_hmd(hmd);
    if (fs::file_size(capture_zip) > static_cast<uint64_t>(kMaxPayload)) throw Error(tr("contributions_service.archive_too_large"));
    // The headset text and the consent travel only inside the ciphertext
    return seal(Kind::Dataset, agreed, cleaned, cancel, progress,
                [&](const fs::path& bundle, const std::string& submission) { dataset_bundle(capture_zip, bundle, submission, [&] { check_pause(cancel); }); });
}

std::string ContributionClient::prepare_issue(std::string_view description, const std::vector<fs::path>& logs, const Terms& agreed,
                                              const Event& cancel, const ProgressCallback& progress) {
    return seal(Kind::Issue, agreed, std::nullopt, cancel, progress,
                [&](const fs::path& bundle, const std::string& submission) { issue_bundle(description, logs, bundle, submission); });
}

std::string ContributionClient::seal(Kind kind, const Terms& agreed, const std::optional<std::string>& hmd, const Event& cancel,
                                     const ProgressCallback& progress,
                                     const std::function<void(const fs::path& bundle, const std::string& submission)>& build) {
    const bool dataset = kind == Kind::Dataset;
    const ServiceConfig service = config(&cancel);
    if (!service.enabled) throw Error(tr("contributions_service.collection_closed"));
    if (!(terms_of(service, kind) == agreed)) throw Error(tr("contributions_service.terms_changed"));
    if (!service.max_bytes.contains(kind)) throw Error(kBadConfiguration);
    const auto limit = static_cast<uint64_t>(service.max_bytes.at(kind));

    Receipt receipt;
    receipt.api = service_;
    receipt.id = random_id();
    receipt.withdrawal_token = random_token();
    receipt.kind = kind;
    receipt.prepared = local_time_text("%Y-%m-%d");
    receipt.terms_version = agreed.version;
    receipt.terms_sha256 = sha256_hex(agreed.text);
    receipt.chunk_bytes = service.chunk_bytes;
    receipt.state = "prepared";
    receipt.hmd = hmd;
    check_pause(cancel);
    progress(tr("contributions_service.progress_preparing"), 0, 0);

    const private_files::TempDir folder(kPrepareFolder, directory_);
    const fs::path bundle = folder.path() / (std::string(kind_name(kind)) + ".zip"), encrypted = folder.path() / "payload.age";
    build(bundle, submission_record(receipt.id, kind, receipt.terms_version, receipt.terms_sha256, receipt.hmd));
    check_pause(cancel);
    // The maintainers refuse what inspect_bundle() refuses: better before the upload
    inspect_bundle(bundle, kind, [&] { check_pause(cancel); });
    check_pause(cancel);
    if (fs::file_size(bundle) > limit)
        throw Error(tr(dataset ? "contributions_service.recording_too_large" : "contributions_service.report_too_large"));
    age::encrypt_file(bundle, encrypted, recipients_, [&] { check_pause(cancel); });
    if (fs::file_size(encrypted) > limit)
        throw Error(tr(dataset ? "contributions_service.encrypted_recording_too_large" : "contributions_service.encrypted_report_too_large"));
    private_files::restrict_access(encrypted);
    Digests sums = digests(encrypted, receipt.chunk_bytes, cancel);
    receipt.size = sums.size;
    receipt.sha256 = std::move(sums.sha256);
    receipt.chunks = std::move(sums.chunks);
    const fs::path payload = payload_path(receipt.id);
    paths::replace(encrypted, payload, paths::kVirusScanS);
    try {
        save_receipt(receipt_path(receipt.id), receipt);
    } catch (...) {
        remove_quietly(payload);
        throw;
    }
    return receipt.id;
}

std::string ContributionClient::resume(std::string_view sid, const Verifier& verify, const ConsentRequest& consent, const Event& cancel,
                                       const ProgressCallback& progress) {
    Receipt receipt = read(sid);
    const fs::path file = receipt_path(sid), payload = payload_path(sid);
    const std::string address = "/v1/submissions/" + receipt.id;
    // What is being sent: a recording or a bug report
    const char* noun = receipt.kind == Kind::Dataset ? "recording" : "report";
    const std::string uploading = tr(fmt::format("contributions_service.progress_uploading_{}", noun));
    const std::string sending = tr(fmt::format("contributions_service.progress_sending_{}", noun));
    const std::string uploaded = tr(fmt::format("contributions_service.progress_uploaded_{}", noun));
    const auto finish = [&](const std::string& state) {
        if (state.empty()) throw Error(kBadAnswer);
        receipt.state = state;
        save_receipt(file, receipt);
        remove_quietly(payload);
        return state;
    };

    check_pause(cancel);
    std::optional<Json> known;  // what the service says about the submission, once it has heard of it
    try {
        known = request({"GET", address, receipt.withdrawal_token, {}, "", &cancel, {}});
    } catch (const ServiceError& error) {
        if (error.status != 404) throw;
    }
    if (known) {
        if (integer_field(*known, "size") != receipt.size || text_field(*known, "sha256") != receipt.sha256 ||
            integer_field(*known, "chunk_bytes") != receipt.chunk_bytes)
            throw Error("Server and local upload manifests differ");
        const std::string state = text_field(*known, "status");
        if (is_finished(state) && state != "cancelled") return finish(state);
    }

    std::error_code ec;
    const bool there = fs::is_regular_file(fs::symlink_status(payload, ec));
    const Digests sums = there ? digests(payload, receipt.chunk_bytes, cancel) : Digests();
    if (sums.sha256 != receipt.sha256 || sums.size != receipt.size || sums.chunks != receipt.chunks)
        throw Error(tr("contributions_service.payload_missing"));

    if (!known) {
        if (is_finished(receipt.state)) throw Error(tr("contributions_service.not_resumable"));
        if (receipt.schema < 3) throw Error(tr("contributions_service.older_version"));
        const ServiceConfig service = config(&cancel);
        if (!service.enabled) throw Error(tr("contributions_service.closed_retained"));
        if (receipt.chunk_bytes != service.chunk_bytes) throw Error(tr("contributions_service.chunk_size_changed"));
        const Terms& terms = terms_of(service, receipt.kind);
        const std::string terms_sha256 = sha256_hex(terms.text);
        if (receipt.terms_version != terms.version || receipt.terms_sha256 != terms_sha256) {
            if (!consent(terms)) throw Paused(tr("contributions_service.terms_declined"));
            receipt.terms_version = terms.version;
            receipt.terms_sha256 = terms_sha256;
            save_receipt(file, receipt);
        }
        progress(tr("contributions_service.progress_verify"), 0, receipt.size);
        const std::string token = verify(service_, cancel, progress);
        check_pause(cancel);
        if (token.empty() || token.size() > kMaxToken) throw Error(tr("contributions_service.verification_incomplete"));
        const Json body = {{"id", receipt.id},
                           {"kind", kind_name(receipt.kind)},
                           {"consent", receipt.consent},
                           {"terms_version", receipt.terms_version},
                           {"terms_sha256", receipt.terms_sha256},
                           {"size", receipt.size},
                           {"sha256", receipt.sha256},
                           {"chunks", receipt.chunks},
                           {"challenge", token}};
        try {
            known = request({"POST", "/v1/submissions", receipt.withdrawal_token, body, "", &cancel, {}});
        } catch (const ServiceError& error) {
            if (receipt.kind == Kind::Issue && !error.code.empty()) throw Error(quota_message(error.code, Kind::Issue));
            throw;
        }
    }

    const auto chunk_size = [&](size_t part) {
        return std::min(receipt.chunk_bytes, receipt.size - static_cast<int64_t>(part) * receipt.chunk_bytes);
    };
    const Json& received = field(*known, "received");
    if (!received.is_array()) throw Error(kBadAnswer);
    std::vector<bool> arrived(receipt.chunks.size());
    int64_t done = 0;
    for (const Json& item : received) {
        const Json& number = field(item, "part");
        const int64_t part = number.is_number_integer() ? integer_field(item, "part") : -1;
        if (part < 0 || part >= static_cast<int64_t>(receipt.chunks.size()) ||
            text_field(item, "sha256") != receipt.chunks[static_cast<size_t>(part)])
            throw Error("Invalid server upload progress");
        if (arrived[static_cast<size_t>(part)]) continue;
        arrived[static_cast<size_t>(part)] = true;
        done += chunk_size(static_cast<size_t>(part));
    }
    receipt.state = "uploading";
    save_receipt(file, receipt);
    progress(uploading, done, receipt.size);

    std::ifstream stream(payload, std::ios::binary);
    for (size_t part = 0; part < receipt.chunks.size(); ++part) {
        if (arrived[part]) continue;
        check_pause(cancel);
        Call put{"PUT", address + "/chunks/" + std::to_string(part), receipt.withdrawal_token, {}, "", &cancel, {}};
        put.bytes.resize(static_cast<size_t>(chunk_size(part)));
        stream.seekg(static_cast<std::streamoff>(part) * receipt.chunk_bytes);
        if (!stream.read(put.bytes.data(), static_cast<std::streamsize>(put.bytes.size())) || sha256_hex(put.bytes) != receipt.chunks[part])
            throw Error("Encrypted payload changed");
        put.on_upload = [&](int64_t sent) {
            check_pause(cancel);
            progress(sending, done + sent, receipt.size);
        };
        for (int attempt = 0;; ++attempt) {
            check_pause(cancel);
            try {
                request(put);
                break;
            } catch (const ServiceError& error) {
                const bool passing = error.status == 500 || error.status == 502 || error.status == 503 || error.status == 504;
                if (!passing || attempt == kAttempts - 1) throw;
            } catch (const http::Error&) {
                if (attempt == kAttempts - 1) throw;
            }
            progress(tr("contributions_service.progress_retrying"), done, receipt.size);
            if (cancel.wait_for(std::ldexp(retry_delay_s_, attempt))) check_pause(cancel);
        }
        done += static_cast<int64_t>(put.bytes.size());
        progress(uploaded, done, receipt.size);
    }
    stream.close();  // finish() deletes the file, which Windows refuses while it is open
    check_pause(cancel);
    const Json completed = request({"POST", address + "/complete", receipt.withdrawal_token, Json::object(), "", &cancel, {}});
    return finish(text_field(completed, "status"));
}

std::string ContributionClient::withdraw(std::string_view sid, const Event* cancel) {
    Receipt receipt = read(sid);
    try {
        const Json answer =
            request({"POST", "/v1/submissions/" + receipt.id + "/withdraw", receipt.withdrawal_token, Json::object(), "", cancel, {}});
        receipt.state = text_field(answer, "status");
        if (receipt.state.empty()) throw Error(kBadAnswer);
    } catch (const ServiceError& error) {
        if (error.status != 404 || (receipt.state != "prepared" && receipt.state != "cancelled")) throw;
        receipt.state = "cancelled";
    }
    save_receipt(receipt_path(sid), receipt);
    remove_quietly(payload_path(sid));
    return receipt.state;
}

void ContributionClient::export_receipt(std::string_view sid, const fs::path& destination) const { save_receipt(destination, read(sid)); }

std::string ContributionClient::import_receipt(const fs::path& source) {
    if (fs::file_size(source) > kMaxReceiptFile) throw Error("Invalid receipt");
    const Receipt receipt = parse_receipt(parse_receipt_file(source), service_);
    const fs::path file = receipt_path(receipt.id);
    if (fs::exists(file)) throw Error("This receipt is already stored on this computer");
    save_receipt(file, receipt);
    return receipt.id;
}

}  // namespace etvr::contrib
