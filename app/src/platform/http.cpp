#include "platform/http.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <exception>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>

#include "core/ascii.hpp"
#include "core/clock.hpp"
#include "core/paths.hpp"
#include "platform/http_proxy.hpp"

namespace etvr::http {

namespace {

constexpr int kMaxRedirects = 30;
constexpr const char* kUserAgent = "EyeTrackVR";
constexpr size_t kMaxIdleSessions = 4;

const std::string* find_header(const Headers& headers, std::string_view name) {
    const auto found = std::find_if(headers.begin(), headers.end(), [&](const auto& h) { return ascii::equals(h.first, name); });
    return found == headers.end() ? nullptr : &found->second;
}

void remove_header(Headers& headers, std::string_view name) {
    std::erase_if(headers, [&](const auto& h) { return ascii::equals(h.first, name); });
}

// ---------------------------------------------------------------- handles

// A curl handle with its own connections, used by one transfer at a time
struct Session {
    CURLM* multi = curl_multi_init();
    CURL* easy = curl_easy_init();

    Session() {
        if (!multi || !easy) throw Error(ErrorKind::Other, "libcurl could not start");
    }
    ~Session() {
        curl_easy_cleanup(easy);
        curl_multi_cleanup(multi);
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};

// Finished sessions, so that the next request to a server finds its connection still open
struct SessionPool {
    std::mutex mutex;
    std::vector<std::unique_ptr<Session>> idle;

    std::unique_ptr<Session> take() {
        {
            std::lock_guard lock(mutex);
            if (!idle.empty()) {
                auto session = std::move(idle.back());
                idle.pop_back();
                return session;
            }
        }
        return std::make_unique<Session>();
    }
    void give(std::unique_ptr<Session> session) {
        std::lock_guard lock(mutex);
        if (idle.size() < kMaxIdleSessions) idle.push_back(std::move(session));
    }
};

SessionPool& pool() {
    // Never destroyed: a transfer may still run while the program exits
    static SessionPool* const instance = [] {
#if !defined(_WIN32)
        // OpenSSL writes to connections the server has dropped, and that signal would end the program. Python ignores it too
        struct sigaction action{};
        if (sigaction(SIGPIPE, nullptr, &action) == 0 && action.sa_handler == SIG_DFL) std::signal(SIGPIPE, SIG_IGN);
#endif
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return new SessionPool;
    }();
    return *instance;
}

// ---------------------------------------------------------------- options

#if !defined(_WIN32)
// The certificate file to trust, "" for libcurl's own choice. A libcurl that came with the app looks where the system it was
// built on keeps them
const std::string& certificate_file() {
    static const std::string file = [] {
        std::error_code ignored;
        for (const char* name : {"REQUESTS_CA_BUNDLE", "CURL_CA_BUNDLE", "SSL_CERT_FILE"}) {
            const std::string path = paths::env(name);
            if (!path.empty() && std::filesystem::is_regular_file(path, ignored)) return path;
        }
        const auto* info = curl_version_info(CURLVERSION_NOW);
        if (info->age >= CURLVERSION_SEVENTH) {
            if (info->cainfo && std::filesystem::exists(info->cainfo, ignored)) return std::string();
            if (info->capath && std::filesystem::is_directory(info->capath, ignored)) return std::string();
        }
        for (const char* path : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem",
                                 "/etc/ca-certificates/extracted/tls-ca-bundle.pem", "/etc/ssl/cert.pem"})
            if (std::filesystem::exists(path, ignored)) return std::string(path);
        return std::string();
    }();
    return file;
}
#endif

void set_tls_options(CURL* easy) {
#if defined(_WIN32)
    // Windows' own certificate store; a revocation server that can't be reached is no reason to fail
    long flags = CURLSSLOPT_REVOKE_BEST_EFFORT;
#if LIBCURL_VERSION_NUM >= 0x074700
    flags |= CURLSSLOPT_NATIVE_CA;
#endif
    curl_easy_setopt(easy, CURLOPT_SSL_OPTIONS, flags);
#else
    if (const std::string& file = certificate_file(); !file.empty()) curl_easy_setopt(easy, CURLOPT_CAINFO, file.c_str());
#endif
}

struct UrlHandle {
    CURLU* handle = curl_url();
    ~UrlHandle() { curl_url_cleanup(handle); }
    UrlHandle() = default;
    UrlHandle(const UrlHandle&) = delete;
    UrlHandle& operator=(const UrlHandle&) = delete;
    // A relative address keeps the rest of the one already set
    bool set(const std::string& url) { return curl_url_set(handle, CURLUPART_URL, url.c_str(), CURLU_URLENCODE) == CURLUE_OK; }
    std::string text() const {
        char* out = nullptr;
        if (curl_url_get(handle, CURLUPART_URL, &out, 0) != CURLUE_OK) return {};
        std::string url(out);
        curl_free(out);
        return url;
    }
};

Url checked_url(const std::string& address) {
    auto url = split_url(address);
    if (!url || (url->scheme != "http" && url->scheme != "https")) throw Error(ErrorKind::BadUrl, "not a valid http address");
    return *url;
}

// requests.should_strip_auth
bool same_site(const Url& from, const Url& to) {
    if (from.host != to.host) return false;
    if (from.scheme == "http" && to.scheme == "https" && from.port_or_default() == 80 && to.port_or_default() == 443) return true;
    return from.scheme == to.scheme && from.port_or_default() == to.port_or_default();
}

ErrorKind kind_of(CURLcode code) {
    switch (code) {
        case CURLE_OPERATION_TIMEDOUT: return ErrorKind::Timeout;
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY: return ErrorKind::HostNotFound;
        case CURLE_URL_MALFORMAT: return ErrorKind::BadUrl;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CERTPROBLEM:
        case CURLE_SSL_CIPHER:
        case CURLE_SSL_CACERT_BADFILE:
        case CURLE_SSL_CRL_BADFILE:
        case CURLE_SSL_ISSUER_ERROR:
        case CURLE_SSL_ENGINE_INITFAILED: return ErrorKind::Tls;
        default: return ErrorKind::Other;
    }
}

[[noreturn]] void throw_timeout() { throw Error(ErrorKind::Timeout, "timed out"); }

[[noreturn]] void throw_curl_error(CURL* easy, CURLcode code) {
    ErrorKind kind = kind_of(code);
    if (kind == ErrorKind::Timeout) throw_timeout();
    if (kind == ErrorKind::HostNotFound) throw Error(kind, "the host name was not found");
    if (code == CURLE_COULDNT_CONNECT) {
        long number = 0;
        curl_easy_getinfo(easy, CURLINFO_OS_ERRNO, &number);
        const std::error_code reason(static_cast<int>(number), std::system_category());
#if defined(_WIN32)
        constexpr int kRefused = 10061, kTimedOut = 10060;  // WSAECONNREFUSED, WSAETIMEDOUT
#else
        constexpr int kRefused = ECONNREFUSED, kTimedOut = ETIMEDOUT;
#endif
        if (number == kRefused) throw Error(ErrorKind::Refused, "connection refused");
        if (number == kTimedOut) throw_timeout();
        if (number) throw Error(kind, "could not connect: " + reason.message());
    }
    throw Error(kind, curl_easy_strerror(code));
}

// ---------------------------------------------------------------- one request

class Transfer {
public:
    // request must stay as it is until the transfer is gone
    explicit Transfer(const Request& request, bool stream)
        : request_(request), stream_(stream), method_(request.method), headers_out_(request.headers), session_(pool().take()) {}
    ~Transfer() {
#if LIBCURL_VERSION_NUM < 0x075700
        // Without CURLOPT_QUICK_EXIT curl waits here for a name lookup that hangs, for seconds
        if (active_ && !connected_ && !finished_) {
            end_in_background();
            return;
        }
#endif
        end();
        // Without these a later curl call on the session could still reach this object
        curl_easy_reset(session_->easy);
        pool().give(std::move(session_));
    }
    Transfer(const Transfer&) = delete;
    Transfer& operator=(const Transfer&) = delete;

    // Sends the request and follows its redirects. A stream returns at the answer's headers, any other request at its end
    void run() {
        for (const auto& [name, value] : headers_out_) {
            if (name.empty() || name.find_first_of(" :\r\n") != std::string::npos || value.find_first_of("\r\n") != std::string::npos)
                throw Error(ErrorKind::Other, "a request header is not valid");
        }
        if (request_.cancel && request_.cancel->is_set()) throw_cancelled();
        UrlHandle address;
        Url url = checked_url(request_.url);
        if (!address.set(request_.url)) throw Error(ErrorKind::BadUrl, "not a valid http address");
        const bool has_body = !request_.body.empty() || method_ == "POST" || method_ == "PUT";
        body_ = has_body ? &request_.body : nullptr;
        for (int redirects = 0;; redirects++) {
            begin(address.text(), url);
            advance([this] { return redirect_ || (stream_ && headers_done_); });
            if (!redirect_) return;
            if (redirects == kMaxRedirects) throw Error(ErrorKind::Other, "too many redirects");
            end();
            const int code = status;
            if (!address.set(*redirect_)) throw Error(ErrorKind::BadUrl, "redirected to an address that is not valid");
            const Url next = checked_url(address.text());
            if (code == 302 || code == 303 || (code == 301 && method_ == "POST")) method_ = "GET";
            if (code != 307 && code != 308) {
                body_ = nullptr;
                for (const char* name : {"Content-Length", "Content-Type", "Transfer-Encoding"}) remove_header(headers_out_, name);
            }
            if (!same_site(url, next)) {
                for (const char* name : {"Authorization", "Cookie"}) remove_header(headers_out_, name);
            }
            url = next;
        }
    }

    bool read_into(std::string& buffer, double deadline) {
        if (request_.cancel && request_.cancel->is_set()) throw_cancelled();
        if (!data.empty()) {  // arrived with the headers
            buffer += data;
            data.clear();
            return true;
        }
        if (finished_) return false;
        const size_t before = buffer.size();
        buffer.swap(data);  // have curl append directly to the caller's buffer
        try {
            advance([&] { return data.size() != before; }, deadline);
        } catch (...) {
            buffer.swap(data);
            throw;
        }
        buffer.swap(data);
        return buffer.size() != before;
    }

    int status = 0;
    Headers headers;
    std::string data;  // the body, or what of a stream has not been read yet

private:
    [[noreturn]] static void throw_cancelled() { throw Error(ErrorKind::Cancelled, "cancelled"); }

    void end() {
        if (active_) curl_multi_remove_handle(session_->multi, session_->easy);
        active_ = false;
        curl_slist_free_all(header_list_);
        header_list_ = nullptr;
    }

#if LIBCURL_VERSION_NUM < 0x075700
    void end_in_background() {
        // Ending reports the progress once more, but this object is gone by then
        curl_easy_setopt(session_->easy, CURLOPT_NOPROGRESS, 1L);
        const auto work = [session = session_.release(), list = header_list_] {
            curl_multi_remove_handle(session->multi, session->easy);
            curl_slist_free_all(list);
            delete session;
        };
        try {
            std::thread(work).detach();
        } catch (const std::system_error&) {
            work();
        }
    }
#endif

    void add_header(const std::string& line) {
        if (curl_slist* list = curl_slist_append(header_list_, line.c_str())) header_list_ = list;
    }

    void begin(const std::string& address, const Url& url) {
        redirect_.reset();
        finished_ = headers_done_ = connected_ = false;
        status = 0;
        CURL* const easy = session_->easy;
        curl_easy_reset(easy);
        curl_easy_setopt(easy, CURLOPT_URL, address.c_str());
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
        curl_easy_setopt(easy, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
        // advance() keeps the time. curl's own limit only comes after it: older versions then wait for a name lookup that hangs
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(request_.connect_timeout_s * 1000) + 1000L);
        curl_easy_setopt(easy, CURLOPT_BUFFERSIZE, 128L * 1024);
#if LIBCURL_VERSION_NUM >= 0x075700
        curl_easy_setopt(easy, CURLOPT_QUICK_EXIT, 1L);  // don't wait for a name lookup that hangs
#endif
        set_tls_options(easy);
        // Devices on the local network have few connections to spare
        curl_easy_setopt(easy, CURLOPT_FORBID_REUSE, stream_ || url.scheme != "https" ? 1L : 0L);
        std::string proxy;
        if (request_.use_proxy) {
            const auto environment = environment_proxies();
            proxy = choose_proxy(environment ? *environment : system_proxies(), url);
        }
        curl_easy_setopt(easy, CURLOPT_PROXY, proxy.c_str());  // "" also keeps curl from looking for one itself
        curl_easy_setopt(easy, CURLOPT_NOPROXY, "");

        if (!stream_) curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");  // all it can undo
        for (const auto& [name, value] : headers_out_) add_header(value.empty() ? name + ";" : name + ": " + value);
        if (!find_header(headers_out_, "User-Agent")) curl_easy_setopt(easy, CURLOPT_USERAGENT, kUserAgent);
        if (body_) {
            // curl would add these two by itself
            add_header("Expect:");
            if (!find_header(headers_out_, "Content-Type")) add_header("Content-Type:");
            curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body_->size()));
            curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body_->data());
            curl_easy_setopt(easy, CURLOPT_UPLOAD_BUFFERSIZE, 256L * 1024);
            curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(easy, CURLOPT_XFERINFODATA, this);
            curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, &Transfer::on_progress);
        }
        if (!(body_ ? method_ == "POST" : method_ == "GET")) curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, method_.c_str());
        curl_easy_setopt(easy, CURLOPT_HTTPHEADER, header_list_);

        curl_easy_setopt(easy, CURLOPT_PREREQDATA, this);
        curl_easy_setopt(easy, CURLOPT_PREREQFUNCTION, &Transfer::on_connected);
        curl_easy_setopt(easy, CURLOPT_HEADERDATA, this);
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &Transfer::on_header);
        curl_easy_setopt(easy, CURLOPT_WRITEDATA, this);
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Transfer::on_body);
        if (const CURLMcode code = curl_multi_add_handle(session_->multi, easy); code != CURLM_OK)
            throw Error(ErrorKind::Other, curl_multi_strerror(code));
        active_ = true;
    }

    // Moves the transfer on until done() or its end
    template <class Done> void advance(const Done& done, double deadline = 0) {
        const Event* cancel = request_.cancel;
        const Event::Watch cancelled(cancel, [this] { curl_multi_wakeup(session_->multi); });
        last_activity_ = now_s();
        while (true) {
            int running = 0;
            const CURLMcode code = curl_multi_perform(session_->multi, &running);
            if (failure_) std::rethrow_exception(std::exchange(failure_, nullptr));
            if (code != CURLM_OK) throw Error(ErrorKind::Other, curl_multi_strerror(code));
            if (done()) return;
            if (!running) return finish();
            if (cancel && cancel->is_set()) throw_cancelled();
            double until = last_activity_ + (connected_ ? request_.read_timeout_s : request_.connect_timeout_s);
            if (deadline > 0) until = std::min(until, deadline);
            const double left = until - now_s();
            if (left <= 0) throw_timeout();
            const double wait_ms = std::min(left * 1000 + 1, 1000.0);
            curl_multi_poll(session_->multi, nullptr, 0, static_cast<int>(wait_ms), nullptr);
        }
    }

    void finish() {
        finished_ = true;
        int left = 0;
        while (const CURLMsg* message = curl_multi_info_read(session_->multi, &left)) {
            if (message->msg == CURLMSG_DONE && message->data.result != CURLE_OK)
                throw_curl_error(session_->easy, message->data.result);
        }
        if (body_ && request_.on_upload && reported_ != body_->size()) request_.on_upload(body_->size(), body_->size());
    }

    // ---- called by curl, whose C frames no exception may cross

    template <class Work> bool guarded(const Work& work) {
        try {
            work();
            return true;
        } catch (...) {
            failure_ = std::current_exception();
            return false;
        }
    }

    static int on_connected(void* self, char*, char*, int, int) {
        auto* transfer = static_cast<Transfer*>(self);
        transfer->connected_ = true;
        transfer->last_activity_ = now_s();
        return CURL_PREREQFUNC_OK;
    }

    static int on_progress(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t sent) {
        auto* transfer = static_cast<Transfer*>(self);
        const uint64_t total = transfer->body_ ? transfer->body_->size() : 0;
        const uint64_t now = std::min(static_cast<uint64_t>(sent), total);
        if (now == transfer->reported_) return 0;
        transfer->reported_ = now;
        transfer->last_activity_ = now_s();
        if (!transfer->request_.on_upload) return 0;
        return transfer->guarded([&] { transfer->request_.on_upload(now, total); }) ? 0 : 1;
    }

    static size_t on_header(char* text, size_t size, size_t count, void* self) {
        const size_t bytes = size * count;
        auto* transfer = static_cast<Transfer*>(self);
        return transfer->guarded([&] { transfer->take_header(std::string_view(text, bytes)); }) ? bytes : 0;
    }

    void take_header(std::string_view line) {
        last_activity_ = now_s();
        if (headers_done_) return;  // a chunked body's trailers
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
        if (line.empty()) {
            if (status < 200) return;  // "100 Continue": the real answer follows
            headers_done_ = true;
            const bool redirects = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
            if (const std::string* location = find_header(headers, "Location"); redirects && request_.follow_redirects && location)
                redirect_ = *location;
            return;
        }
        if (line.starts_with("HTTP/")) {
            headers.clear();
            status = 0;
            line.remove_prefix(std::min(line.find(' '), line.size()));
            while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
            for (; !line.empty() && line.front() >= '0' && line.front() <= '9' && status < 100; line.remove_prefix(1))
                status = status * 10 + (line.front() - '0');
            return;
        }
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) return;
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
        headers.emplace_back(line.substr(0, colon), value);
    }

    static size_t on_body(char* bytes, size_t size, size_t count, void* self) {
        const size_t length = size * count;
        auto* transfer = static_cast<Transfer*>(self);
        if (transfer->redirect_) return length;
        return transfer->guarded([&] { transfer->take_body(std::string_view(bytes, length)); }) ? length : 0;
    }

    void take_body(std::string_view chunk) {
        last_activity_ = now_s();
        if (stream_) {
            data += chunk;
            return;
        }
        received_ += chunk.size();
        if (request_.max_response_bytes && received_ > request_.max_response_bytes)
            throw Error(ErrorKind::TooLarge, "the answer is too large");
        if (request_.on_data && status >= 200 && status < 300)
            request_.on_data(chunk);
        else
            data += chunk;
    }

    const Request& request_;
    const bool stream_;
    std::string method_;
    Headers headers_out_;
    const std::string* body_ = nullptr;
    std::unique_ptr<Session> session_;
    curl_slist* header_list_ = nullptr;
    bool active_ = false, connected_ = false, headers_done_ = false, finished_ = false;
    std::optional<std::string> redirect_;
    uint64_t received_ = 0, reported_ = UINT64_MAX;
    double last_activity_ = 0;
    std::exception_ptr failure_;
};

class CurlStream final : public Stream {
public:
    explicit CurlStream(const Request& request) : request_(request), transfer_(request_, true) {
        transfer_.run();
    }
    int status() const override { return transfer_.status; }
    std::string header(std::string_view name) const override {
        const std::string* value = find_header(transfer_.headers, name);
        return value ? *value : std::string();
    }
    bool read_into(std::string& buffer, double deadline) override { return transfer_.read_into(buffer, deadline); }

private:
    Request request_;
    Transfer transfer_;
};

class CurlClient final : public Client {
public:
    Response send(const Request& request) override {
        Transfer transfer(request, false);
        transfer.run();
        Response response;
        response.status = transfer.status;
        response.headers = std::move(transfer.headers);
        response.body = std::move(transfer.data);
        return response;
    }
    std::unique_ptr<Stream> open(const Request& request) override { return std::make_unique<CurlStream>(request); }
};

}  // namespace

Request& Request::set_json(const nlohmann::json& value) {
    body = value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    remove_header(headers, "Content-Type");
    headers.emplace_back("Content-Type", "application/json");
    return *this;
}

nlohmann::json Response::json() const { return nlohmann::json::parse(body); }

std::string Response::header(std::string_view name) const {
    const std::string* value = find_header(headers, name);
    return value ? *value : std::string();
}

void Response::raise_for_status() const {
    if (status >= 400) throw Error(ErrorKind::Status, "HTTP " + std::to_string(status), status);
}

Client& default_client() {
    static CurlClient client;
    return client;
}

}  // namespace etvr::http
