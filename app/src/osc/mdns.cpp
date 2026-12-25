#include "osc/mdns.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <exception>

#include "core/clock.hpp"

namespace etvr::mdns {
namespace {

constexpr size_t kHeaderSize = 12;
constexpr uint16_t kClassIn = 1;
constexpr uint16_t kTopBit = 0x8000;  // of a class: cache flush in a record, unicast answer wanted in a question
constexpr uint16_t kResponse = 0x8000, kAuthoritative = 0x0400;
constexpr int kMaxPointers = 20;
constexpr int kMaxQuestions = 64;

// Failed receives one lookup puts up with: a dead socket fails every time
constexpr int kMaxReceiveErrors = 5;

void append_u16(std::string& out, unsigned value) {
    out.push_back(static_cast<char>(value >> 8));
    out.push_back(static_cast<char>(value));
}
void append_u32(std::string& out, uint32_t value) {
    append_u16(out, value >> 16);
    append_u16(out, value & 0xFFFF);
}
void append_header(std::string& out, unsigned id, unsigned flags, size_t questions, size_t answers, size_t additionals) {
    append_u16(out, id);
    append_u16(out, flags);
    for (const size_t count : {questions, answers, size_t{0}, additionals}) append_u16(out, static_cast<unsigned>(count));
}
void append_question(std::string& out, std::string_view name, uint16_t type) {
    out += encode_name(name);
    append_u16(out, type);
    append_u16(out, kClassIn);
}

uint8_t byte_at(std::string_view packet, size_t offset) { return static_cast<uint8_t>(packet[offset]); }

// Reads a packet from front to back. Every getter returns false past the end
class Reader {
public:
    explicit Reader(std::string_view packet, size_t offset = 0) : packet_(packet), offset_(offset) {}

    bool u16(uint16_t& out) {
        if (packet_.size() < offset_ + 2) return false;
        out = static_cast<uint16_t>(byte_at(packet_, offset_) << 8 | byte_at(packet_, offset_ + 1));
        offset_ += 2;
        return true;
    }
    bool name(std::string& out) {
        auto decoded = decode_name(packet_, offset_);
        if (!decoded) return false;
        out = std::move(decoded->first);
        offset_ = decoded->second;
        return true;
    }
    void skip(size_t size) { offset_ += size; }
    size_t offset() const { return offset_; }

private:
    std::string_view packet_;
    size_t offset_;
};

class SharedPortSocket final : public Socket {
public:
    // any_port: where 5353 is taken
    SharedPortSocket(bool any_port, bool responder) {
        socket_.set_reuse_address();
        try {
            socket_.bind("", kPort);
        } catch (const std::exception&) {
            if (!any_port) throw;
            socket_.bind("", 0);
        }
        if (responder) socket_.set_multicast_ttl(255);
        socket_.set_multicast_loop(true);
    }
    bool join(const std::string& interface_ip) override {
        return succeeds([&] { socket_.join_multicast(kGroup, interface_ip); });
    }
    bool send_multicast(std::string_view packet, const std::string& interface_ip) override {
        return succeeds([&] {
            if (!interface_ip.empty()) socket_.set_multicast_interface(interface_ip);
            socket_.send_to({kGroup, kPort}, packet);
        });
    }
    bool send_to(const net::Endpoint& to, std::string_view packet) override {
        return succeeds([&] { socket_.send_to(to, packet); });
    }
    Received receive(net::Datagram& packet, double timeout_s) override {
        try {
            std::optional<net::Datagram> received = socket_.receive(timeout_s);
            if (!received) return Received::Timeout;
            packet = std::move(*received);
            return Received::Packet;
        } catch (const std::exception&) {
            return Received::Error;
        }
    }
    void wake() override { socket_.wake(); }

private:
    template <class Call>
    static bool succeeds(const Call& call) {
        try {
            call();
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }
    net::UdpSocket socket_;
};

}  // namespace

std::string encode_name(std::string_view name) {
    std::string out;
    out.reserve(name.size() + 2);
    while (!name.empty() && name.back() == '.') name.remove_suffix(1);
    while (!name.empty()) {
        const std::string_view label = name.substr(0, name.find('.'));
        out.push_back(static_cast<char>(label.size()));
        out.append(label);
        name.remove_prefix(std::min(label.size() + 1, name.size()));
    }
    out.push_back('\0');
    return out;
}

std::optional<std::pair<std::string, size_t>> decode_name(std::string_view packet, size_t offset) {
    std::string name;
    std::optional<size_t> end;
    for (int pointers = 0; offset < packet.size();) {
        const size_t length = byte_at(packet, offset);
        if ((length & 0xC0) == 0xC0) {
            if (++pointers > kMaxPointers || offset + 1 >= packet.size()) return std::nullopt;
            if (!end) end = offset + 2;
            offset = (length & 0x3F) << 8 | byte_at(packet, offset + 1);
            continue;
        }
        if (length == 0) return std::pair(std::move(name), end.value_or(offset + 1));
        if (!name.empty()) name.push_back('.');
        name.append(packet.substr(offset + 1, length));
        offset += 1 + length;
    }
    return std::nullopt;
}

std::optional<Query> parse_query(std::string_view packet) {
    if (packet.size() < kHeaderSize) return std::nullopt;
    Query query;
    uint16_t flags = 0, count = 0;
    Reader header(packet);
    header.u16(query.id);
    header.u16(flags);
    header.u16(count);
    if (flags & kResponse) return std::nullopt;  // possibly our own, looped back
    Reader reader(packet, kHeaderSize);
    for (int i = 0; i < std::min<int>(count, kMaxQuestions); ++i) {
        Question question;
        uint16_t type_class = 0;
        if (!reader.name(question.name) || !reader.u16(question.type) || !reader.u16(type_class)) return std::nullopt;
        for (char& c : question.name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        while (!question.name.empty() && question.name.back() == '.') question.name.pop_back();
        question.unicast = (type_class & kTopBit) != 0;
        query.questions.push_back(std::move(question));
    }
    return query;
}

std::string build_query(std::string_view service) {
    std::string packet;
    append_header(packet, 0, 0, 1, 0, 0);
    append_question(packet, service, kTypePtr);
    return packet;
}

std::vector<SrvRecord> parse_srv_records(std::string_view packet) {
    std::vector<SrvRecord> found;
    Reader reader(packet, 4);
    uint16_t questions = 0, sections[3] = {};
    if (!reader.u16(questions) || !reader.u16(sections[0]) || !reader.u16(sections[1]) || !reader.u16(sections[2])) return found;
    std::string name;
    for (int i = 0; i < questions; ++i) {
        if (!reader.name(name)) return found;
        reader.skip(4);
    }
    for (int i = 0; i < sections[0] + sections[1] + sections[2]; ++i) {
        uint16_t type = 0, size = 0;
        if (!reader.name(name) || !reader.u16(type)) return found;
        reader.skip(6);  // class and TTL
        if (!reader.u16(size)) return found;
        if (type == kTypeSrv && size >= 6) {
            Reader data(packet, reader.offset() + 4);  // after priority and weight
            uint16_t port = 0;
            SrvRecord record;
            if (!data.u16(port)) return found;
            data.name(record.target);  // a damaged one does not matter: VRChat is on this PC
            record.owner = name;
            record.port = port;
            found.push_back(std::move(record));
        }
        reader.skip(size);
    }
    return found;
}

std::string encode_record(std::string_view name, uint16_t type, uint32_t ttl_s, std::string_view rdata, bool unique) {
    std::string record = encode_name(name);
    append_u16(record, type);
    append_u16(record, unique ? kClassIn | kTopBit : kClassIn);
    append_u32(record, ttl_s);
    append_u16(record, static_cast<unsigned>(rdata.size()));
    record.append(rdata);
    return record;
}

std::string build_response(const std::vector<std::string>& answers, const std::vector<std::string>& additionals, uint16_t id,
                           const std::vector<Question>& questions) {
    std::string packet;
    append_header(packet, id, kResponse | kAuthoritative, questions.size(), answers.size(), additionals.size());
    for (const Question& question : questions) append_question(packet, question.name, question.type);
    for (const std::string& record : answers) packet += record;
    for (const std::string& record : additionals) packet += record;
    return packet;
}

std::unique_ptr<Socket> open_lookup_socket() { return std::make_unique<SharedPortSocket>(true, false); }
std::unique_ptr<Socket> open_responder_socket() { return std::make_unique<SharedPortSocket>(false, true); }

std::vector<std::string> candidate_interfaces() {
    std::vector<std::string> found = {net::kLoopback, "0.0.0.0"};
    for (std::string& address : net::local_addresses()) found.push_back(std::move(address));
    return found;
}

std::optional<net::Endpoint> discover_vrchat_oscquery(double timeout_s, const Event* stop, std::string_view instance_prefix,
                                                      const SocketFactory& open, const AddressLookup& interfaces) {
    std::unique_ptr<Socket> socket;
    try {
        socket = open();
    } catch (const std::exception&) {
        return std::nullopt;
    }
    const std::optional<std::vector<std::string>> addresses = look_up_unless_stopped(interfaces, stop);
    if (!addresses) return std::nullopt;
    std::vector<std::string> joined;
    for (const std::string& address : *addresses) {
        if (socket->join(address)) joined.push_back(address);  // one adapter that refuses only costs that one
    }
    if (joined.empty()) joined.emplace_back();  // the system's default

    const std::string query = build_query(kOscJsonService);
    const double start = now_s(), deadline = start + timeout_s;
    // Responders answer the same multicast question at most once a second
    std::deque<double> ask_at = {start, start + 1.1, start + 2.2};
    int errors = 0;
    const Event::Watch stopped(stop, [&] { socket->wake(); });
    net::Datagram packet;
    for (double now = start; now < deadline; now = now_s()) {
        if (stop && stop->is_set()) return std::nullopt;
        while (!ask_at.empty() && ask_at.front() <= now) {
            ask_at.pop_front();
            bool sent = false;
            for (const std::string& address : joined) sent |= socket->send_multicast(query, address);
            if (!sent) return std::nullopt;
        }
        double wait = deadline - now;
        if (!ask_at.empty()) wait = std::min(wait, ask_at.front() - now);
        const Socket::Received received = socket->receive(packet, wait);
        if (received == Socket::Received::Error && ++errors >= kMaxReceiveErrors) return std::nullopt;
        if (received != Socket::Received::Packet) continue;
        for (const SrvRecord& record : parse_srv_records(packet.data)) {
            if (record.owner.rfind(instance_prefix, 0) == 0 && record.owner.find(kOscJsonService) != std::string::npos) {
                return net::Endpoint{net::kLoopback, static_cast<uint16_t>(record.port)};
            }
        }
    }
    return std::nullopt;
}

}  // namespace etvr::mdns
