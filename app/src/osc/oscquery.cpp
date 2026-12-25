#include "osc/oscquery.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <deque>
#include <exception>
#include <list>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "core/sync.hpp"
#include "platform/http.hpp"
#include "platform/net.hpp"

namespace etvr::oscquery {
namespace {

const log::Logger logger("oscquery");

constexpr std::string_view kTxtRecord("\x09txtvers=1", 10);
constexpr std::string_view kLoopbackAddress("\x7F\0\0\x01", 4);
constexpr double kMulticastIntervalS = 1.0;  // RFC 6762 section 6
constexpr double kReceiveS = 1.0;            // stop() ends it early

constexpr double kAcceptS = 10.0;  // stop() ends it early
constexpr double kRequestS = 10.0;
constexpr size_t kMaxLine = 8192;
constexpr int kMaxHeaders = 100;

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string be16(int value) { return {static_cast<char>(value >> 8), static_cast<char>(value)}; }

bool contains(const std::vector<std::string>& records, const std::string& record) {
    return std::find(records.begin(), records.end(), record) != records.end();
}

std::string random_instance() {
    constexpr std::string_view kLetters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::random_device device;
    std::uniform_int_distribution<size_t> pick(0, kLetters.size() - 1);
    std::string name = "EyeTrackVR-";
    for (int i = 0; i < 6; ++i) name.push_back(kLetters[pick(device)]);
    return name;
}

// The node of a path like "/avatar/change"; nullptr when there is none
const Json* find_node(const Json& root, std::string_view path) {
    const Json* node = &root;
    while (!path.empty()) {
        if (path.front() != '/') return nullptr;
        path.remove_prefix(1);
        const std::string part(path.substr(0, path.find('/')));
        path.remove_prefix(part.size());
        const auto contents = node->find("CONTENTS");
        if (contents == node->end()) return nullptr;
        const auto child = contents->find(part);
        if (child == contents->end()) return nullptr;
        node = &*child;
    }
    return node;
}

struct Reply {
    int status = 200;
    std::string body;
};

std::string http_text(const Reply& reply) {
    const char* reason = reply.status == 200   ? "OK"
                         : reply.status == 204 ? "No Content"
                         : reply.status == 404 ? "Not Found"
                         : reply.status == 501 ? "Not Implemented"
                                               : "Bad Request";
    return fmt::format("HTTP/1.0 {} {}\r\nServer: EyeTrackVR-OSCQuery\r\n{}Content-Length: {}\r\n\r\n{}", reply.status, reason,
                       reply.body.empty() ? "" : "Content-Type: application/json\r\n", reply.body.size(), reply.body);
}

}  // namespace

Json build_tree(const Endpoints& endpoints) {
    Json root = {{"FULL_PATH", "/"}, {"ACCESS", 0}, {"CONTENTS", Json::object()}};
    for (const auto& [address, endpoint] : endpoints) {
        Json* node = &root;
        std::string path;
        for (size_t start = 0; start < address.size();) {
            const size_t end = std::min(address.find('/', start), address.size());
            const std::string part = address.substr(start, end - start);
            start = end + 1;
            if (part.empty()) continue;
            path += "/" + part;
            Json& child = (*node)["CONTENTS"][part];
            if (child.is_null()) child = {{"FULL_PATH", path}, {"ACCESS", 0}};
            node = &child;
        }
        if (node == &root) continue;
        (*node)["TYPE"] = endpoint.type;
        (*node)["ACCESS"] = endpoint.access;
        (*node)["DESCRIPTION"] = endpoint.description;
    }
    return root;
}

// ---------------------------------------------------------------- mDNS

struct MdnsResponder::Impl {
    std::string instance;
    std::string host;
    std::map<std::string, int> services;  // lower case
    mdns::SocketFactory open;
    std::vector<std::string> interfaces;

    std::unique_ptr<mdns::Socket> socket;
    std::vector<std::string> joined;
    std::map<std::pair<std::string, uint16_t>, double> last_multicast;  // by question
    std::atomic<bool> running{false};
    std::thread thread;

    std::string full_name(const std::string& service) const { return instance + "." + service; }

    std::string ptr(const std::string& service, uint32_t ttl_s) const {
        return mdns::encode_record(service, mdns::kTypePtr, ttl_s, mdns::encode_name(full_name(service)), false);
    }
    std::string srv(const std::string& service, uint32_t ttl_s) const {
        const std::string data = std::string(4, '\0') + be16(services.at(service)) + mdns::encode_name(host);
        return mdns::encode_record(full_name(service), mdns::kTypeSrv, std::min(ttl_s, kUniqueTtlS), data, true);
    }
    std::string txt(const std::string& service, uint32_t ttl_s) const {
        return mdns::encode_record(full_name(service), mdns::kTypeTxt, ttl_s, kTxtRecord, true);
    }
    std::string a(uint32_t ttl_s) const {
        return mdns::encode_record(host, mdns::kTypeA, std::min(ttl_s, kUniqueTtlS), kLoopbackAddress, true);
    }

    void multicast(const std::string& packet) {
        for (const std::string& address : joined) socket->send_multicast(packet, address);
    }

    void run(const MdnsResponder& responder) {
        log::set_thread_name("oscquery-mdns");
        // RFC 6762 section 8.3: announce twice, a second apart
        std::deque<double> announce_at = {now_s(), now_s() + 1.0};
        net::Datagram packet;
        while (running) {
            if (!announce_at.empty() && now_s() >= announce_at.front()) {
                announce_at.pop_front();
                multicast(mdns::build_response(responder.all_records(), {}));
            }
            const mdns::Socket::Received received = socket->receive(packet, announce_at.empty() ? kReceiveS : announce_at.front() - now_s());
            if (received == mdns::Socket::Received::Error) return;
            if (received != mdns::Socket::Received::Packet) continue;
            try {
                handle(responder, packet);
            } catch (const std::exception& error) {  // a hostile packet must never stop the responder
                logger.debug("Ignoring malformed mDNS packet: {}", error.what());
            }
        }
    }

    void handle(const MdnsResponder& responder, const net::Datagram& packet) {
        const std::optional<mdns::Query> query = mdns::parse_query(packet.data);
        if (!query) return;
        if (packet.from.port != mdns::kPort) {
            // A one-shot querier (RFC 6762 section 6.7) wants its id and questions back, by unicast
            const Answer reply = responder.answer(query->questions, kLegacyTtlS);
            if (!reply.answers.empty()) {
                socket->send_to(packet.from, mdns::build_response(reply.answers, reply.additionals, query->id, reply.answered));
            }
            return;
        }
        std::vector<mdns::Question> unicast, due;
        const double now = now_s();
        for (const mdns::Question& question : query->questions) {
            if (question.unicast) {
                unicast.push_back(question);
                continue;
            }
            const auto last = last_multicast.find({question.name, question.type});
            if (last == last_multicast.end() || now - last->second >= kMulticastIntervalS) due.push_back(question);
        }
        if (const Answer reply = responder.answer(unicast); !reply.answers.empty()) {
            socket->send_to(packet.from, mdns::build_response(reply.answers, reply.additionals));
        }
        if (const Answer reply = responder.answer(due); !reply.answers.empty()) {
            for (const mdns::Question& question : reply.answered) last_multicast[{question.name, question.type}] = now;
            multicast(mdns::build_response(reply.answers, reply.additionals));
        }
    }
};

MdnsResponder::MdnsResponder(std::string instance, std::map<std::string, int> services, mdns::SocketFactory open,
                             std::vector<std::string> interfaces)
    : impl_(std::make_unique<Impl>()) {
    impl_->host = instance + ".local";
    impl_->instance = std::move(instance);
    for (const auto& [service, port] : services) impl_->services[lower(service)] = port;
    impl_->open = std::move(open);
    impl_->interfaces = std::move(interfaces);
}
MdnsResponder::~MdnsResponder() { stop(); }

void MdnsResponder::start() {
    if (impl_->running) return;
    std::unique_ptr<mdns::Socket> socket = impl_->open();
    impl_->joined.clear();
    for (const std::string& address : impl_->interfaces) {
        if (socket->join(address)) impl_->joined.push_back(address);
    }
    if (impl_->joined.empty()) throw std::runtime_error("could not join the mDNS multicast group on any interface");
    impl_->socket = std::move(socket);
    impl_->running = true;
    impl_->thread = std::thread([this] { impl_->run(*this); });
}

void MdnsResponder::stop() {
    if (!impl_->running.exchange(false)) return;
    impl_->socket->wake();
    impl_->thread.join();
    impl_->multicast(mdns::build_response(all_records(0), {}));
    impl_->socket.reset();
}

std::vector<std::string> MdnsResponder::all_records(uint32_t ttl_s) const {
    std::vector<std::string> records;
    for (const auto& [service, port] : impl_->services) {
        records.push_back(impl_->ptr(service, ttl_s));
        records.push_back(impl_->srv(service, ttl_s));
        records.push_back(impl_->txt(service, ttl_s));
    }
    records.push_back(impl_->a(ttl_s));
    return records;
}

MdnsResponder::Answer MdnsResponder::answer(const std::vector<mdns::Question>& questions, uint32_t ttl_s) const {
    Answer reply;
    const auto add = [&reply](std::vector<std::string>& target, std::string record) {
        if (!contains(reply.answers, record) && !contains(reply.additionals, record)) target.push_back(std::move(record));
    };
    for (const mdns::Question& question : questions) {
        const auto asks = [&question](uint16_t type) { return question.type == type || question.type == mdns::kTypeAny; };
        const auto instance = std::find_if(impl_->services.begin(), impl_->services.end(),
                                           [&](const auto& service) { return lower(impl_->full_name(service.first)) == question.name; });
        if (impl_->services.count(question.name) && asks(mdns::kTypePtr)) {
            add(reply.answers, impl_->ptr(question.name, ttl_s));
            add(reply.additionals, impl_->srv(question.name, ttl_s));
            add(reply.additionals, impl_->txt(question.name, ttl_s));
            add(reply.additionals, impl_->a(ttl_s));
        } else if (question.name == mdns::kServicesMeta && asks(mdns::kTypePtr)) {
            for (const auto& [service, port] : impl_->services) {
                add(reply.answers, mdns::encode_record(mdns::kServicesMeta, mdns::kTypePtr, ttl_s, mdns::encode_name(service), false));
            }
        } else if (instance != impl_->services.end() && (asks(mdns::kTypeSrv) || asks(mdns::kTypeTxt))) {
            if (asks(mdns::kTypeSrv)) add(reply.answers, impl_->srv(instance->first, ttl_s));
            if (asks(mdns::kTypeTxt)) add(reply.answers, impl_->txt(instance->first, ttl_s));
            add(reply.additionals, impl_->a(ttl_s));
        } else if (question.name == lower(impl_->host) && asks(mdns::kTypeA)) {
            add(reply.answers, impl_->a(ttl_s));
        } else {
            continue;
        }
        reply.answered.push_back(question);
    }
    return reply;
}

// ---------------------------------------------------------------- HTTP

struct Advertiser::Impl {
    struct Connection {
        explicit Connection(net::TcpSocket accepted) : socket(std::move(accepted)) {}
        net::TcpSocket socket;
        std::atomic<bool> done{false};
        std::thread thread;
    };

    explicit Impl(mdns::SocketFactory factory) : open(std::move(factory)) {}

    const mdns::SocketFactory open;
    const std::string instance = random_instance();
    int osc_port = 0;
    int http_port = 0;
    Json tree;
    std::atomic<bool> seen{false};
    std::atomic<bool> stopping{false};
    std::optional<net::TcpListener> listener;
    std::thread thread;
    std::list<Connection> connections;  // the accept thread's, until it has ended
    std::unique_ptr<MdnsResponder> responder;

    void mark_seen() {
        if (!seen.exchange(true)) logger.info("OSCQuery: {} was queried; VRChat can now find the OSC receiver", instance);
    }

    Json host_info() const {
        return {{"NAME", instance},
                {"EXTENSIONS", {{"ACCESS", true}, {"CLIPMODE", false}, {"RANGE", false}, {"TYPE", true}, {"VALUE", false}}},
                {"OSC_IP", net::kLoopback},
                {"OSC_PORT", osc_port},
                {"OSC_TRANSPORT", "UDP"}};
    }

    // target: "/avatar/change?TYPE"
    Reply get(std::string_view target) const {
        target = target.substr(0, target.find('#'));
        const size_t mark = target.find('?');
        const std::string_view query = mark == std::string_view::npos ? std::string_view() : target.substr(mark + 1);
        if (query == "HOST_INFO") return {200, host_info().dump()};
        std::string path = http::url_unquote(target.substr(0, mark));
        while (!path.empty() && path.back() == '/') path.pop_back();
        const Json* node = find_node(tree, path);
        if (!node) return {404, ""};
        if (query.empty()) return {200, node->dump()};
        std::string attribute(query);
        for (char& c : attribute) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        const auto value = node->find(attribute);
        if (value == node->end()) return {204, ""};
        return {200, Json::object({{attribute, *value}}).dump()};
    }

    void serve(net::TcpSocket& socket) {
        std::string request, header;
        if (!socket.read_line(request, kRequestS, kMaxLine)) return;
        for (int i = 0; i < kMaxHeaders; ++i) {
            if (!socket.read_line(header, kRequestS, kMaxLine)) return;
            if (header.empty() || header == "\r") break;
        }
        const size_t method_end = request.find(' ');
        const size_t target_end = method_end == std::string::npos ? method_end : request.find_first_of(" \r", method_end + 1);
        Reply reply{400, ""};
        if (target_end != std::string::npos) {
            if (request.compare(0, method_end, "GET") == 0) {
                mark_seen();
                reply = get(std::string_view(request).substr(method_end + 1, target_end - method_end - 1));
            } else {
                reply.status = 501;
            }
        }
        socket.send_all(http_text(reply));
        socket.shutdown_send();
    }

    void run() {
        log::set_thread_name("oscquery-http");
        while (!stopping) {
            connections.remove_if([](Connection& connection) {
                if (!connection.done) return false;
                connection.thread.join();
                return true;
            });
            try {
                std::optional<net::TcpSocket> accepted = listener->accept(kAcceptS);
                if (!accepted || stopping) continue;
                Connection& connection = connections.emplace_back(std::move(*accepted));
                connection.thread = std::thread([this, &connection] {
                    try {
                        serve(connection.socket);
                    } catch (const std::exception& error) {  // the caller went away
                        logger.debug("OSCQuery request failed: {}", error.what());
                    }
                    connection.done = true;
                });
            } catch (const std::exception& error) {
                logger.warning("OSCQuery HTTP server: {}", error.what());
                sleep_s(0.05);
            }
        }
    }

    void stop() {
        if (responder) responder->stop();
        responder.reset();
        if (!thread.joinable()) return;
        stopping = true;
        listener->wake();
        thread.join();
        listener.reset();
        for (Connection& connection : connections) {
            connection.socket.shutdown();
            if (connection.thread.joinable()) connection.thread.join();
        }
        connections.clear();
    }
};

Advertiser::Advertiser(mdns::SocketFactory open) : impl_(std::make_unique<Impl>(std::move(open))) {}
Advertiser::~Advertiser() { stop(); }

void Advertiser::start(int osc_port, const Endpoints& endpoints) {
    impl_->osc_port = osc_port;
    impl_->tree = build_tree(endpoints);
    impl_->stopping = false;
    impl_->listener.emplace(net::kLoopback, uint16_t{0});
    impl_->http_port = impl_->listener->port();
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
    try {
        impl_->responder = std::make_unique<MdnsResponder>(
            impl_->instance,
            std::map<std::string, int>{{mdns::kOscJsonService, impl_->http_port}, {mdns::kOscService, osc_port}}, impl_->open);
        impl_->responder->start();
    } catch (...) {
        impl_->stop();
        throw;
    }
    logger.info("OSCQuery: advertising {} (OSC udp {}, HTTP tcp {})", impl_->instance, osc_port, impl_->http_port);
}

void Advertiser::stop() { impl_->stop(); }
const std::string& Advertiser::instance() const { return impl_->instance; }
int Advertiser::http_port() const { return impl_->http_port; }
bool Advertiser::discovered() const { return impl_->seen; }

}  // namespace etvr::oscquery
