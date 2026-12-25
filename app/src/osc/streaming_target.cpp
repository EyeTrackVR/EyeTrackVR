#include "osc/streaming_target.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>

#include "core/clock.hpp"
#include "osc/osc_client.hpp"

namespace etvr::streaming_target {
namespace {

constexpr std::streamoff kTailBytes = 256 * 1024;  // these logs grow for days; the newest entries are at the end

// Reads the pieces of a log line one after another. After a failure everything fails
class Scanner {
public:
    Scanner(std::string_view text, size_t offset) : text_(text), offset_(offset) {}

    bool literal(std::string_view expected) {
        if (text_.substr(offset_, expected.size()) != expected) return false;
        offset_ += expected.size();
        return true;
    }
    template <class Accept>
    bool some(Accept accept, std::string_view* out = nullptr) {
        const size_t start = offset_;
        while (offset_ < text_.size() && accept(static_cast<unsigned char>(text_[offset_]))) ++offset_;
        if (out) *out = text_.substr(start, offset_ - start);
        return offset_ > start;
    }
    bool digits() { return some([](int c) { return std::isdigit(c) != 0; }); }
    // Four numbers with dots between them, whatever their size
    bool address(std::string_view& out) {
        const size_t start = offset_;
        if (!(digits() && literal(".") && digits() && literal(".") && digits() && literal(".") && digits())) return false;
        out = text_.substr(start, offset_ - start);
        return true;
    }

private:
    std::string_view text_;
    size_t offset_;
};

// Calls match with a scanner behind every occurrence of prefix
template <class Match>
void for_each(std::string_view text, std::string_view prefix, Match match) {
    for (size_t at = text.find(prefix); at != std::string_view::npos; at = text.find(prefix, at + prefix.size())) {
        Scanner scanner(text, at + prefix.size());
        match(scanner);
    }
}

// An address a PC on the network can have
bool usable(std::string_view ip) {
    if (!net::is_ipv4(ip)) return false;
    const int first = std::stoi(std::string(ip.substr(0, ip.find('.'))));
    const bool multicast = first >= 224 && first <= 239;
    const bool broadcast = ip.size() >= 4 && ip.substr(ip.size() - 4) == ".255";
    return first != 127 && !multicast && ip != "0.0.0.0" && !broadcast;
}

std::string tail(const paths::fs::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return "";
    const std::streamoff size = file.tellg();
    const std::streamoff start = std::max<std::streamoff>(0, size - kTailBytes);
    std::string text(static_cast<size_t>(std::max<std::streamoff>(0, size - start)), '\0');
    file.seekg(start);
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(file.gcount()));
    return text;
}

}  // namespace

bool is_auto(std::string_view address) {
    std::string text = trimmed(address);
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text == kAuto;
}

void use_auto_on_frame(ConfigStore& store, bool on_steam_frame) {
    if (!on_steam_frame || store.get()->settings.gui_osc_auto_on_frame) return;
    store.edit(
        [](Config& config) {
            // VRChat runs on the PC the headset streams from, not on the headset
            const std::string address = trimmed(config.settings.gui_osc_address);
            if (address == net::kLoopback || address == "localhost") config.settings.gui_osc_address = kAuto;
            config.settings.gui_osc_auto_on_frame = true;
        },
        true);
}

std::optional<std::string> vrlink_peer(std::string_view log) {
    constexpr std::string_view kStart = "Starting session with ID";
    const size_t start = log.rfind(kStart);
    if (start == std::string_view::npos) return std::nullopt;
    const std::string_view session = log.substr(start + kStart.size());

    std::map<std::string_view, std::string_view> peers;  // by our own address
    for_each(session, "SetPeer ", [&](Scanner& line) {
        std::string_view own, peer;
        if (line.address(own) && line.literal(" -> ") && line.address(peer)) peers[own] = peer;
    });
    std::string_view peer;
    for_each(session, "AddAndInitLinkTransfer ", [&](Scanner& line) {
        std::string_view own;
        if (!line.address(own) || !line.literal(" / PEERED: true")) return;
        if (const auto found = peers.find(own); found != peers.end()) peer = found->second;
    });
    std::string_view state;
    for_each(session, "Output stream (", [&](Scanner& line) {
        line.literal("-");
        std::string_view word;
        if (line.digits() && line.literal(") state changed: ") &&
            line.some([](int c) { return std::isalnum(c) || c == '_'; }, &word)) {
            state = word;
        }
    });
    if (state == "unconnected" || !usable(peer)) return std::nullopt;  // the stream ended
    return std::string(peer);
}

std::optional<std::string> remote_play_peer(std::string_view log) {
    std::optional<std::string> newest;
    for_each(log, "Received broadcast message from client ", [&](Scanner& line) {
        std::string_view ip;
        if (!line.digits() || !line.literal(" (")) return;
        line.some([](int c) { return c != ')'; });
        if (line.literal("): ") && line.address(ip) && line.literal(":27036") && usable(ip)) newest = std::string(ip);
    });
    return newest;
}

paths::fs::path steam_logs_dir() { return paths::home_dir() / ".local" / "share" / "Steam" / "logs"; }

std::optional<std::string> mdns_vrchat_host(double timeout_s, const Event* stop, const mdns::SocketFactory& open,
                                            const std::function<std::vector<std::string>()>& own) {
    std::unique_ptr<mdns::Socket> socket;
    try {
        socket = open();
    } catch (const std::exception&) {
        return std::nullopt;
    }
    socket->join("0.0.0.0");  // asking works without it
    if (!socket->send_multicast(mdns::build_query(mdns::kOscJsonService), "")) return std::nullopt;
    const double deadline = now_s() + timeout_s;
    const Event::Watch stopped(stop, [&] { socket->wake(); });
    net::Datagram packet;
    std::optional<std::vector<std::string>> own_addresses;
    for (double left = timeout_s; left > 0; left = deadline - now_s()) {
        if (stop && stop->is_set()) return std::nullopt;
        const auto received = socket->receive(packet, left);
        if (received == mdns::Socket::Received::Error) return std::nullopt;
        if (received == mdns::Socket::Received::Timeout) continue;
        const std::string& source = packet.from.address;
        if (!usable(source)) continue;
        const std::vector<mdns::SrvRecord> records = mdns::parse_srv_records(packet.data);
        if (std::none_of(records.begin(), records.end(),
                         [](const mdns::SrvRecord& record) { return record.owner.rfind(mdns::kVrchatInstance, 0) == 0; })) {
            continue;
        }
        if (!own_addresses) own_addresses = own();
        if (std::find(own_addresses->begin(), own_addresses->end(), source) == own_addresses->end()) return source;
    }
    return std::nullopt;
}

Target resolve(bool use_mdns, const Event* stop, const paths::fs::path& logs_dir, const mdns::SocketFactory& open) {
    if (auto peer = vrlink_peer(tail(logs_dir / "vrlink.txt"))) return {*peer, "Steam Link VR session"};
    if (auto peer = remote_play_peer(tail(logs_dir / "remote_connections.txt"))) return {*peer, "Steam remote play"};
    if (use_mdns) {
        if (auto peer = mdns_vrchat_host(1.5, stop, open)) return {*peer, "VRChat mDNS"};
    }
    return {net::kLoopback, "no streaming PC found"};
}

}  // namespace etvr::streaming_target
