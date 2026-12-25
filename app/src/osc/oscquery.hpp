// Tells VRChat where our OSC receiver listens: an OSCQuery HTTP server on loopback and its mDNS answers (osc/oscquery.py)
#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/config.hpp"
#include "osc/mdns.hpp"

namespace etvr::oscquery {

struct Endpoint {
    std::string type;  // OSC type tag, "T" or "s"
    int access = 2;    // 1 read, 2 write
    std::string description;
};
using Endpoints = std::map<std::string, Endpoint>;  // by OSC address

// The OSCQuery document of the root node, "/"
Json build_tree(const Endpoints& endpoints);

inline constexpr uint32_t kSharedTtlS = 4500;
inline constexpr uint32_t kUniqueTtlS = 120;
inline constexpr uint32_t kLegacyTtlS = 10;

// Answers mDNS queries for our services, at most once a second per question when multicast
class MdnsResponder {
public:
    // services: service name to port
    MdnsResponder(std::string instance, std::map<std::string, int> services,
                  mdns::SocketFactory open = mdns::open_responder_socket,
                  std::vector<std::string> interfaces = mdns::candidate_interfaces());
    ~MdnsResponder();  // stop()

    // Throws std::exception when no socket can be opened or no interface joins the group. Then announces twice
    void start();
    // Says goodbye on the network. Blocks for up to 0.5 s
    void stop();

    struct Answer {
        std::vector<std::string> answers;
        std::vector<std::string> additionals;
        std::vector<mdns::Question> answered;  // the questions that were ours
    };
    Answer answer(const std::vector<mdns::Question>& questions, uint32_t ttl_s = kSharedTtlS) const;
    std::vector<std::string> all_records(uint32_t ttl_s = kSharedTtlS) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class Advertiser {
public:
    explicit Advertiser(mdns::SocketFactory open = mdns::open_responder_socket);
    ~Advertiser();  // stop()

    // Throws std::exception, with nothing left running, when HTTP or mDNS cannot start
    void start(int osc_port, const Endpoints& endpoints);
    // Blocks for up to about 0.5 s
    void stop();

    const std::string& instance() const;  // "EyeTrackVR-XXXXXX", new for every object
    int http_port() const;                // 0 unless started
    bool discovered() const;              // anything has asked the HTTP server, normally VRChat

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::oscquery
