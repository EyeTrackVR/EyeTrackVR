// The mDNS both sides of OSCQuery need: finding VRChat, and answering for our own receiver (pyvrcft/mdns.py, osc/oscquery.py)
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/sync.hpp"
#include "osc/name_lookup.hpp"
#include "platform/net.hpp"

namespace etvr::mdns {

inline constexpr const char* kGroup = "224.0.0.251";
inline constexpr int kPort = 5353;
inline constexpr const char* kOscJsonService = "_oscjson._tcp.local";
inline constexpr const char* kOscService = "_osc._udp.local";
inline constexpr const char* kServicesMeta = "_services._dns-sd._udp.local";
inline constexpr const char* kVrchatInstance = "VRChat-Client";
inline constexpr uint16_t kTypeA = 1, kTypePtr = 12, kTypeTxt = 16, kTypeSrv = 33, kTypeAny = 255;

// ---------------------------------------------------------------- packets

std::string encode_name(std::string_view name);
// The name at offset, following compression, and the offset after it. nullopt past the end or in a pointer loop
std::optional<std::pair<std::string, size_t>> decode_name(std::string_view packet, size_t offset);

struct Question {
    std::string name;  // lower case, no trailing dot
    uint16_t type = 0;
    bool unicast = false;  // the asker wants the answer sent to it alone
};
struct Query {
    uint16_t id = 0;
    std::vector<Question> questions;
};
// nullopt for a response or a malformed packet
std::optional<Query> parse_query(std::string_view packet);
// A PTR question for service
std::string build_query(std::string_view service);

struct SrvRecord {
    std::string owner;
    int port = 0;
    std::string target;
};
// Every SRV record up to the first malformed one
std::vector<SrvRecord> parse_srv_records(std::string_view packet);

// One encoded resource record. unique sets the cache-flush bit
std::string encode_record(std::string_view name, uint16_t type, uint32_t ttl_s, std::string_view rdata, bool unique);
// A response. questions are echoed back, with the id, to one-shot askers
std::string build_response(const std::vector<std::string>& answers, const std::vector<std::string>& additionals, uint16_t id = 0,
                           const std::vector<Question>& questions = {});

// ---------------------------------------------------------------- sockets

// Used by one thread at a time, but for wake(). No call throws
class Socket {
public:
    enum class Received { Packet, Timeout, Error };

    virtual ~Socket() = default;
    // Joins the mDNS group on one IPv4 interface. False when it refuses
    virtual bool join(const std::string& interface_ip) = 0;
    // To the mDNS group out of one interface, or the system's default when interface_ip is empty
    virtual bool send_multicast(std::string_view packet, const std::string& interface_ip) = 0;
    virtual bool send_to(const net::Endpoint& to, std::string_view packet) = 0;
    // Blocks for up to timeout_s
    virtual Received receive(net::Datagram& packet, double timeout_s) = 0;
    // Ends a receive() on another thread early, and every later one that has nothing to take
    virtual void wake() {}
};
using SocketFactory = std::function<std::unique_ptr<Socket>()>;
// Both share port 5353 with other programs and throw std::exception when no socket can be had.
// For asking: any free port when 5353 is taken
std::unique_ptr<Socket> open_lookup_socket();
// For answering: port 5353 only, multicast TTL 255
std::unique_ptr<Socket> open_responder_socket();

// IPv4 addresses to join the group on: loopback, 0.0.0.0, then this PC's own. Looks up the host name, which may block
std::vector<std::string> candidate_interfaces();

// VRChat's OSCQuery HTTP server on this PC (address is always 127.0.0.1), or nullopt. Blocks for up to timeout_s;
// setting stop (may be null) ends it at once, also while interfaces is running
std::optional<net::Endpoint> discover_vrchat_oscquery(double timeout_s = 3.0, const Event* stop = nullptr,
                                                      std::string_view instance_prefix = kVrchatInstance,
                                                      const SocketFactory& open = open_lookup_socket,
                                                      const AddressLookup& interfaces = candidate_interfaces);

}  // namespace etvr::mdns
