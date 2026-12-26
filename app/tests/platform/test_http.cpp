#include <algorithm>
#include <atomic>
#include <csignal>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/clock.hpp"
#include "doctest.h"
#include "platform/http.hpp"
#include "platform/http_proxy.hpp"
#include "platform/net.hpp"

using namespace etvr;

namespace {

struct Seen {
    std::string method, target, body;
    http::Headers headers;
    std::string header(const std::string& name) const {
        http::Response lookup;
        lookup.headers = headers;
        return lookup.header(name);
    }
};

// Answers every request on a free loopback port with what the handler sends, then closes the connection
class Server {
public:
    using Handler = std::function<void(const Seen&, net::TcpSocket&)>;
    explicit Server(Handler handler) : handler_(std::move(handler)), listener_(net::kLoopback) {
        thread_ = std::thread([this] {
            while (!stop_) {
                if (auto connection = listener_.accept(0.02))
                    connections_.emplace_back([this, c = std::make_shared<net::TcpSocket>(std::move(*connection))] { serve(*c); });
            }
        });
    }
    ~Server() {
        stop_ = true;
        thread_.join();
        for (auto& connection : connections_) connection.join();
    }
    uint16_t port() const { return listener_.port(); }
    std::string url(const std::string& path = "/") const { return "http://127.0.0.1:" + std::to_string(port()) + path; }
    std::vector<Seen> seen() {
        std::lock_guard lock(mutex_);
        return seen_;
    }
    std::atomic<int> dropped{0};  // connections the client gave up

private:
    void serve(net::TcpSocket& socket) {
        try {
            Seen request;
            std::string line;
            if (!socket.read_line(line, 5) || line.empty() || line.back() != '\r') return;  // the TLS test
            request.method = line.substr(0, line.find(' '));
            request.target = line.substr(request.method.size() + 1, line.rfind(' ') - request.method.size() - 1);
            while (socket.read_line(line, 5) && line != "\r") {
                const size_t colon = line.find(':');
                request.headers.emplace_back(line.substr(0, colon), line.substr(colon + 2, line.size() - colon - 3));
            }
            if (const std::string length = request.header("Content-Length"); !length.empty()) {
                request.body.resize(std::stoul(length));
                if (!socket.read_exact(request.body.data(), request.body.size(), 5)) return;
            }
            {
                std::lock_guard lock(mutex_);
                seen_.push_back(request);
            }
            handler_(request, socket);
        } catch (const std::exception&) {  // gone, or not HTTP: the TLS test
            dropped++;
        }
    }

    Handler handler_;
    net::TcpListener listener_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::vector<std::thread> connections_;
    std::mutex mutex_;
    std::vector<Seen> seen_;
};

std::string answer(const std::string& status, const std::string& body = "", const std::string& headers = "") {
    return "HTTP/1.1 " + status + "\r\n" + headers + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

http::Request request(const std::string& url) {
    http::Request r;
    r.url = url;
    r.use_proxy = false;
    r.read_timeout_s = 5;
    return r;
}

http::Response send(const http::Request& r) { return http::default_client().send(r); }

http::ErrorKind error_of(const http::Request& r) {
    try {
        send(r);
    } catch (const http::Error& error) {
        return error.kind;
    }
    FAIL("no error");
    return http::ErrorKind::Other;
}

}  // namespace

TEST_CASE("split_url takes addresses apart like urlsplit") {
    const auto url = http::split_url(" HTTPS://User:p%40ss@Example.COM:8443/a%20b/c?x=1&y=2#top");
    REQUIRE(url);
    CHECK(url->scheme == "https");
    CHECK(url->user == "User");
    CHECK(url->password == "p%40ss");
    CHECK(url->host == "example.com");
    CHECK(url->port == 8443);
    CHECK(url->path == "/a%20b/c");
    CHECK(url->query == "x=1&y=2");
    CHECK(url->fragment == "top");

    CHECK(http::split_url("http://cam")->path.empty());
    CHECK(http::split_url("http://cam")->port_or_default() == 80);
    CHECK(http::split_url("https://cam:/")->port_or_default() == 443);
    CHECK(http::split_url("http://cam?a=b/c")->query == "a=b/c");
    CHECK(http::split_url("http://a@b@cam/")->user == "a@b");
    const auto v6 = http::split_url("http://[FE80::1%en0]:81/stream");
    REQUIRE(v6);
    CHECK(v6->host == "fe80::1%en0");
    CHECK(v6->port == 81);
    for (const char* bad : {"", "cam", "COM3", "/dev/ttyACM0", "http:///x", "http://:80/", "http://cam:65536/", "http://cam:8o/",
                            "http://[::1/", "http://[cam]/", "mailto:a@b"})
        CHECK_MESSAGE(!http::split_url(bad), bad);
}

TEST_CASE("url_unquote") {
    CHECK(http::url_unquote("a%20b+c%C3%A9") == "a b+c\xC3\xA9");
    CHECK(http::url_unquote("100%") == "100%");
    CHECK(http::url_unquote("%zz%4") == "%zz%4");
    CHECK(http::url_unquote("%41") == "A");
}

TEST_CASE("a request and its answer") {
    Server server([](const Seen&, net::TcpSocket& s) {
        s.send_all(answer("201 Created", R"({"ok": true})", "X-Thing:  a: b \r\nContent-Type: application/json\r\n"));
    });
    http::Request r = request(server.url("/path?q=1"));
    r.headers = {{"Accept", "application/json"}, {"X-Empty", ""}};
    const http::Response response = send(r);
    CHECK(response.status == 201);
    CHECK(response.ok());
    CHECK(response.header("x-thing") == "a: b");
    CHECK(response.header("missing").empty());
    CHECK(response.json()["ok"] == true);

    r.method = "PUT";
    r.headers = {{"User-Agent", "Test/1"}};
    r.body = std::string("a\0b", 3);
    send(r);
    r = request(server.url());
    r.method = "POST";
    r.set_json({{"k", "\xC3\xA9"}});
    send(r);
    r = request(server.url());
    r.method = "DELETE";
    send(r);

    const auto seen = server.seen();
    REQUIRE(seen.size() == 4);
    CHECK(seen[0].method == "GET");
    CHECK(seen[0].target == "/path?q=1");
    CHECK(seen[0].header("User-Agent") == "EyeTrackVR");
    CHECK(seen[0].header("Accept") == "application/json");
    CHECK(std::any_of(seen[0].headers.begin(), seen[0].headers.end(), [](const auto& h) { return h.first == "X-Empty"; }));
    CHECK(seen[1].method == "PUT");
    CHECK(seen[1].body == std::string("a\0b", 3));
    CHECK(seen[1].header("User-Agent") == "Test/1");
    CHECK(seen[1].header("Content-Type").empty());
    CHECK(seen[2].method == "POST");
    CHECK(seen[2].header("Content-Type") == "application/json");
    CHECK(nlohmann::json::parse(seen[2].body)["k"] == "\xC3\xA9");
    CHECK(seen[3].method == "DELETE");
}

TEST_CASE("a compressed answer is unpacked") {
    // gzip.compress(b"hello hello hello", mtime=0)
    static const unsigned char kPacked[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0xff, 0xcb, 0x48, 0xcd,
                                            0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x90, 0x00, 0x80, 0x88, 0xf9, 0xe5, 0x11, 0x00, 0x00, 0x00};
    const std::string packed(reinterpret_cast<const char*>(kPacked), sizeof kPacked);
    Server server([&](const Seen&, net::TcpSocket& s) { s.send_all(answer("200 OK", packed, "Content-Encoding: gzip\r\n")); });
    CHECK(send(request(server.url())).body == "hello hello hello");
    CHECK(server.seen()[0].header("Accept-Encoding").find("gzip") != std::string::npos);
}

TEST_CASE("redirects") {
    Server other([](const Seen&, net::TcpSocket& s) { s.send_all(answer("200 OK", "other")); });
    Server server([&](const Seen& seen, net::TcpSocket& s) {
        const std::string code = seen.target.substr(1, 3);
        if (seen.target == "/end")
            s.send_all(answer("200 OK", "end"));
        else if (seen.target == "/loop")
            s.send_all(answer("302 Found", "", "Location: /loop\r\n"));
        else if (seen.target == "/file")
            s.send_all(answer("302 Found", "", "Location: file:///etc/hosts\r\n"));
        else if (seen.target == "/away")
            s.send_all(answer("302 Found", "moved", "Location: " + other.url() + "\r\n"));
        else
            s.send_all(answer(code + " Moved", "moved", "Location: end\r\n"));
    });
    http::Request r = request(server.url("/302"));
    r.headers = {{"Authorization", "Bearer x"}};
    CHECK(send(r).body == "end");
    CHECK(server.seen()[1].header("Authorization") == "Bearer x");

    r.url = server.url("/away");
    CHECK(send(r).body == "other");
    CHECK(other.seen()[0].header("Authorization").empty());

    // What becomes of a method and its body: requests' rules
    for (const auto& [code, method, kept] : {std::tuple("301", "GET", false), std::tuple("303", "GET", false),
                                             std::tuple("307", "POST", true), std::tuple("308", "POST", true)}) {
        http::Request post = request(server.url(std::string("/") + code));
        post.method = "POST";
        post.body = "data";
        CHECK(send(post).body == "end");
        CHECK_MESSAGE(server.seen().back().method == method, code);
        CHECK(server.seen().back().body == (kept ? "data" : ""));
    }

    r.follow_redirects = false;
    const http::Response stopped = send(r);
    CHECK(stopped.status == 302);
    CHECK(stopped.body == "moved");
    CHECK(error_of(request(server.url("/loop"))) == http::ErrorKind::Other);
    CHECK(error_of(request(server.url("/file"))) == http::ErrorKind::BadUrl);
}

TEST_CASE("what goes wrong has a kind") {
    CHECK(error_of(request("ftp://127.0.0.1/")) == http::ErrorKind::BadUrl);
    CHECK(error_of(request("cam")) == http::ErrorKind::BadUrl);
    uint16_t closed = 0;
    { closed = net::TcpListener().port(); }
    CHECK(error_of(request("http://127.0.0.1:" + std::to_string(closed) + "/")) == http::ErrorKind::Refused);

    Server server([](const Seen& seen, net::TcpSocket& s) {
        if (seen.target == "/silent") return sleep_s(0.6);
        if (seen.target == "/half") {
            s.send_all("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc");
            return sleep_s(0.6);
        }
        if (seen.target == "/cut") return s.send_all("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc");
        s.send_all(answer(seen.target == "/big" ? "200 OK" : "404 Not Found", std::string(5000, 'x')));
    });
    for (const char* path : {"/silent", "/half"}) {
        http::Request slow = request(server.url(path));
        slow.read_timeout_s = 0.2;
        const double start = now_s();
        CHECK(error_of(slow) == http::ErrorKind::Timeout);
        CHECK(now_s() - start < 0.5);
    }
    CHECK(error_of(request(server.url("/cut"))) == http::ErrorKind::Other);
    http::Request big = request(server.url("/big"));
    big.max_response_bytes = 4999;
    CHECK(error_of(big) == http::ErrorKind::TooLarge);
    big.max_response_bytes = 5000;
    CHECK(send(big).body.size() == 5000);

    http::Request secure = request("https" + server.url("/big").substr(4));
    secure.read_timeout_s = 1;
    CHECK(error_of(secure) == http::ErrorKind::Tls);

    // The TLS handshake counts as connecting
    const net::TcpListener silent(net::kLoopback);
    http::Request unanswered = request("https://127.0.0.1:" + std::to_string(silent.port()) + "/");
    unanswered.connect_timeout_s = 0.2;
    const double start = now_s();
    CHECK(error_of(unanswered) == http::ErrorKind::Timeout);
    CHECK(now_s() - start < 0.5);

    http::Request bad_header = request(server.url("/big"));
    bad_header.headers = {{"X-A", "1\r\nX-B: 2"}};
    CHECK(error_of(bad_header) == http::ErrorKind::Other);

    const http::Response missing = send(request(server.url("/missing")));
    CHECK(missing.status == 404);
    try {
        missing.raise_for_status();
        FAIL("no error");
    } catch (const http::Error& error) {
        CHECK(error.kind == http::ErrorKind::Status);
        CHECK(error.status == 404);
    }
}

TEST_CASE("the read timeout counts silence, not the whole transfer") {
    Server server([](const Seen&, net::TcpSocket& s) {
        s.send_all("HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\n");
        for (int i = 0; i < 8; i++) {
            sleep_s(0.1);
            s.send_all("x");
        }
    });
    http::Request r = request(server.url());
    r.read_timeout_s = 0.4;
    CHECK(send(r).body == "xxxxxxxx");
}

#if !defined(_WIN32)
TEST_CASE("a connection the server drops does not end the program") {
    Server server([](const Seen&, net::TcpSocket& s) { s.send_all(answer("200 OK")); });
    send(request(server.url()));
    raise(SIGPIPE);  // what OpenSSL brings about when it writes to such a connection
}
#endif

TEST_CASE("cancelling") {
    Server server([](const Seen&, net::TcpSocket&) { sleep_s(1.0); });
    Event cancel;
    http::Request r = request(server.url());
    r.cancel = &cancel;
    std::thread later([&] {
        sleep_s(0.2);
        cancel.set();
    });
    const double start = now_s();
    CHECK(error_of(r) == http::ErrorKind::Cancelled);
    CHECK(now_s() - start < 0.5);
    later.join();
    CHECK(error_of(r) == http::ErrorKind::Cancelled);  // before it starts
}

TEST_CASE("downloads and uploads in pieces") {
    const std::string content(3'000'000, 'z');
    Server server([&](const Seen& seen, net::TcpSocket& s) {
        s.send_all(seen.target == "/error" ? answer("500 Oops", "reason") : answer("200 OK", content));
    });
    http::Request r = request(server.url());
    std::string got;
    r.on_data = [&](std::string_view chunk) { got += chunk; };
    CHECK(send(r).body.empty());
    CHECK(got == content);

    r.url = server.url("/error");
    got.clear();
    CHECK(send(r).body == "reason");
    CHECK(got.empty());

    struct Stop {};
    r.url = server.url();
    r.on_data = [](std::string_view) { throw Stop(); };
    CHECK_THROWS_AS(send(r), Stop);

    http::Request upload = request(server.url());
    upload.method = "PUT";
    upload.body = content;
    std::vector<uint64_t> sent;
    upload.on_upload = [&](uint64_t done, uint64_t total) {
        CHECK(total == content.size());
        sent.push_back(done);
    };
    send(upload);
    CHECK(server.seen().back().body == content);
    REQUIRE(!sent.empty());
    CHECK(sent.back() == content.size());
    CHECK(std::is_sorted(sent.begin(), sent.end()));
}

TEST_CASE("a stream hands over bytes as they come") {
    std::atomic<bool> go_on{false};
    Server server([&](const Seen& seen, net::TcpSocket& s) {
        s.send_all("HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n");
        s.send_all("one");
        while (!go_on) sleep_s(0.01);
        s.send_all("two");
        if (seen.target == "/end") return;
        if (seen.target == "/hang") return sleep_s(0.6);
        for (int i = 0; i < 500; i++) {
            s.send_all(std::string(10'000, 'f'));
            sleep_s(0.005);
        }
    });
    http::Client& client = http::default_client();
    {
        const auto stream = client.open(request(server.url("/end")));
        CHECK(stream->status() == 200);
        CHECK(stream->header("content-type") == "multipart/x-mixed-replace; boundary=frame");
        CHECK(stream->read() == "one");
        go_on = true;
        CHECK(stream->read() == "two");
        CHECK(stream->read().empty());
        CHECK(stream->read().empty());
    }
    {
        http::Request r = request(server.url("/hang"));
        r.read_timeout_s = 0.2;
        const auto stream = client.open(r);
        std::string got;
        while (got.size() < 6) got += stream->read();
        CHECK(got == "onetwo");
        CHECK_THROWS_AS(stream->read(), http::Error);
    }
    {
        const auto stream = client.open(request(server.url("/hang")));
        std::string got = "prefix";
        while (got.size() < 12) REQUIRE(stream->read_into(got));
        const double start = now_s();
        CHECK_THROWS_AS(stream->read_into(got, start + 0.05), http::Error);
        CHECK(now_s() - start < 0.5);
        CHECK(got == "prefixonetwo");
    }
    client.open(request(server.url("/endless")))->read();
    for (int i = 0; i < 200 && !server.dropped; i++) sleep_s(0.01);
    CHECK(server.dropped == 1);
}

TEST_CASE("many threads at once") {
    Server server([](const Seen& seen, net::TcpSocket& s) { s.send_all(answer("200 OK", seen.target)); });
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 10; i++) {
                const std::string path = "/" + std::to_string(t) + "-" + std::to_string(i);
                if (send(request(server.url(path))).body == path) good++;
            }
        });
    for (auto& thread : threads) thread.join();
    CHECK(good == 80);
}

TEST_CASE("the proxy a request goes through") {
    const auto pick = [](const http::ProxySettings& settings, const char* url) { return choose_proxy(settings, *http::split_url(url)); };
    http::ProxySettings environment;
    environment.from_environment = true;
    environment.http = "http://proxy:1";
    environment.https = "http://proxy:2";
    environment.bypass = {"corp.example", ".dots.example", "10.0.0.0/8", "localhost:8080"};
    CHECK(pick(environment, "http://a.example/") == "http://proxy:1");
    CHECK(pick(environment, "https://a.example/") == "http://proxy:2");
    CHECK(pick(environment, "https://git.corp.example/").empty());
    CHECK(pick(environment, "https://dots.example/").empty());
    CHECK(pick(environment, "http://10.1.2.3/").empty());
    CHECK(pick(environment, "http://11.1.2.3/") == "http://proxy:1");
    CHECK(pick(environment, "http://localhost:8080/").empty());
    CHECK(pick(environment, "http://localhost:8081/") == "http://proxy:1");
    environment.bypass = {"*"};
    CHECK(pick(environment, "http://a.example/").empty());

    http::ProxySettings mac;
    mac.http = "http://proxy:1";
    mac.bypass = {"*.local", "169.254/16"};
    CHECK(pick(mac, "http://frame.local/").empty());
    CHECK(pick(mac, "http://169.254.7.7/").empty());
    CHECK(pick(mac, "http://169.255.7.7/") == "http://proxy:1");
    CHECK(pick(mac, "https://a.example/").empty());

    const auto one = http::parse_windows_proxies("proxy:3128", "192.168.*; <local>");
    CHECK(one.http == "http://proxy:3128");
    CHECK(one.https == "http://proxy:3128");
    CHECK(pick(one, "http://192.168.1.5/").empty());
    CHECK(pick(one, "http://printer/").empty());
    CHECK(pick(one, "http://a.example/") == "http://proxy:3128");
    const auto many = http::parse_windows_proxies("http=a:1;https=https://b:2;ftp=c:3", "");
    CHECK(many.http == "http://a:1");
    CHECK(many.https == "https://b:2");
    for (const auto& [server, proxy] : {std::pair("socks=s:9", "socks4://s:9"), std::pair("socks=socks://s:9", "socks4://s:9"),
                                        std::pair("socks=socks5://s:9", "socks5://s:9")})
        CHECK(http::parse_windows_proxies(server, "").https == proxy);
}
