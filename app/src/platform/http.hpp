// HTTP(S) requests over libcurl (requests, urllib.request)
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "core/sync.hpp"

namespace etvr::http {

struct Url {
    std::string scheme;    // lower case
    std::string user, password;
    std::string host;      // lower case, IPv6 without brackets
    std::optional<int> port;
    std::string path;      // "" or starting with "/", still %-encoded
    std::string query, fragment;
    int port_or_default() const { return port ? *port : scheme == "https" ? 443 : 80; }
};
// urlsplit() for addresses with a host; nullopt for anything else or a bad port
std::optional<Url> split_url(std::string_view url);
std::string url_unquote(std::string_view text);  // %XX only, "+" stays

using Headers = std::vector<std::pair<std::string, std::string>>;

struct Request {
    std::string method = "GET";  // GET, POST, PUT, DELETE
    std::string url;             // http or https only, also after redirects
    Headers headers;             // User-Agent is "EyeTrackVR" unless given here
    std::string body;
    double connect_timeout_s = 10.0;
    double read_timeout_s = 30.0;     // the longest silence; the whole transfer has no limit
    bool follow_redirects = true;     // Authorization isn't sent on to another host
    bool use_proxy = true;            // the system's. Off for this PC and the local network
    uint64_t max_response_bytes = 0;  // fails with TooLarge beyond; 0: no limit

    // The callbacks run on the thread of send(). What they throw ends the transfer and comes out of send() unchanged
    // Bytes of body sent, and its size
    std::function<void(uint64_t sent, uint64_t total)> on_upload;
    // Takes the body of a 2xx answer as it arrives; Response::body then stays empty
    std::function<void(std::string_view chunk)> on_data;
    const Event* cancel = nullptr;  // once set, the transfer fails with Cancelled at once. Must outlive it, also a Stream

    Request& set_json(const nlohmann::json& value);  // the body and its Content-Type
};

enum class ErrorKind { Timeout, Refused, HostNotFound, Tls, Cancelled, TooLarge, BadUrl, Status, Other };

// requests.RequestException. what() is short, in English and names no headers
class Error : public std::runtime_error {
public:
    Error(ErrorKind kind, const std::string& message, int status = 0) : std::runtime_error(message), kind(kind), status(status) {}
    ErrorKind kind;
    int status;  // of a Status error
};

struct Response {
    int status = 0;
    Headers headers;
    std::string body;  // gzip and deflate undone

    bool ok() const { return status >= 200 && status < 300; }
    std::string header(std::string_view name) const;  // any case; "" when missing
    void raise_for_status() const;                    // throws a Status error from 400 up
    nlohmann::json json() const;
};

// An answer read piece by piece, for a camera's endless MJPEG. One thread; the destructor drops the connection
class Stream {
public:
    virtual ~Stream() = default;
    virtual int status() const = 0;
    virtual std::string header(std::string_view name) const = 0;
    // Append what arrives next. False at EOF. Timeout after read_timeout_s or at deadline (now_s, 0 for none).
    virtual bool read_into(std::string& buffer, double deadline = 0) = 0;
    std::string read() {
        std::string data;
        read_into(data);
        return data;
    }
};

class Client {
public:
    virtual ~Client() = default;
    // Blocks for the whole answer. An answer with any status is a Response; no answer throws Error
    virtual Response send(const Request& request) = 0;
    // Blocks until the headers are here. on_data, on_upload and max_response_bytes are ignored
    virtual std::unique_ptr<Stream> open(const Request& request) = 0;
};

// The libcurl one, for any number of threads. Functions that talk HTTP take a Client& that defaults to it, so tests can
// pass their own
Client& default_client();

}  // namespace etvr::http
