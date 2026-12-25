// UDP and TCP sockets (socket). Failures throw std::system_error; compare its code() with std::errc, which works for Winsock's
// codes too. Nothing needs to be initialised first
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace etvr::net {

inline constexpr const char* kLoopback = "127.0.0.1";

struct Endpoint {
    std::string address;  // numeric, IPv4 or IPv6
    uint16_t port = 0;
    bool operator==(const Endpoint&) const = default;
};

std::string host_name();
// DNS, mDNS (.local) and hosts file lookup. IPv4 only unless any_family. Empty when unknown. Blocks, for seconds at worst
std::vector<std::string> resolve(const std::string& host, bool any_family = false);
// This PC's IPv4 addresses without 127.*, sorted: those of its host name and the one packets to the LAN leave from
std::vector<std::string> local_addresses();
bool is_ipv4(std::string_view text);
bool is_loopback(std::string_view address);  // 127.* or ::1

struct Datagram {
    std::string data;
    Endpoint from;
};

// send_to(), receive() and close() may be called from different threads; set the options before that. Receive buffers grow
// to a whole datagram
class UdpSocket {
public:
    explicit UdpSocket(bool ipv6 = false);
    ~UdpSocket();
    UdpSocket(UdpSocket&& other) noexcept;
    UdpSocket& operator=(UdpSocket&& other) noexcept;

    // "" is every address, port 0 any free port. std::errc::address_in_use when taken
    void bind(const std::string& address, uint16_t port);
    Endpoint local() const;

    // For many packets to one address on this PC, which then cost the system less: send_to() only goes there from now on, and
    // receive() only takes what comes from there. Before the first send_to()
    void connect(const Endpoint& to);
    // An empty packet is allowed (it wakes a receive()). "255.255.255.255" needs set_broadcast()
    void send_to(const Endpoint& to, std::string_view data);
    // The next datagram, or nullopt after timeout_s (0: only what is already here). Reports of an unreachable port, which
    // Windows raises here for an earlier send, are ignored
    std::optional<Datagram> receive(double timeout_s);
    // Wakes a receive() on another thread. From then on they return nullopt when nothing is here, whatever their timeout
    void wake();
    // Wakes a receive() on another thread, which then throws
    void close();

    void set_broadcast(bool on);
    void set_reuse_address();  // SO_REUSEADDR and, where there is one, SO_REUSEPORT. Before bind()
    // IPv4 multicast. interface_address: an adapter's address, or "0.0.0.0"
    void join_multicast(const std::string& group, const std::string& interface_address);
    void set_multicast_interface(const std::string& interface_address);
    void set_multicast_loop(bool on);
    void set_multicast_ttl(int ttl);

private:
    friend std::vector<size_t> wait_readable(const std::vector<const UdpSocket*>& sockets, double timeout_s);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Blocks until a datagram waits on any of them: their indexes, empty after timeout_s
std::vector<size_t> wait_readable(const std::vector<const UdpSocket*>& sockets, double timeout_s);

// One thread reads, any thread may send, shutdown() or shutdown_send()
class TcpSocket {
public:
    // host is a name or a number. std::errc::timed_out, connection_refused, or host_unreachable for an unknown name
    static TcpSocket connect(const std::string& host, uint16_t port, double timeout_s);
    ~TcpSocket();  // closes
    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;

    void set_no_delay(bool on);
    // Blocks until all of it is handed to the system, whole messages from several threads don't mix
    void send_all(std::string_view data);

    // The reads below throw std::errc::timed_out after timeout_s without any new data; a negative timeout never ends.
    // What came so far is kept for the next read
    // What has arrived, 1 to max bytes; "" once the other side has closed
    std::string read_some(size_t max, double timeout_s);
    // Exactly size bytes. False when the connection ended first
    bool read_exact(void* out, size_t size, double timeout_s);
    // Up to "\n", which is left out. False when the connection ended first. std::errc::message_size when longer than max
    bool read_line(std::string& line, double timeout_s, size_t max = 16 * 1024 * 1024);

    void shutdown_send();  // the other side sees the end; reading goes on
    // Ends the connection from any thread: blocked reads return as if it had closed
    void shutdown();

private:
    friend class TcpListener;
    struct Impl;
    explicit TcpSocket(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

class TcpListener {
public:
    // Port 0 takes any free port
    explicit TcpListener(const std::string& address = kLoopback, uint16_t port = 0, int backlog = 16);
    ~TcpListener();
    TcpListener(TcpListener&& other) noexcept;
    TcpListener& operator=(TcpListener&& other) noexcept;
    uint16_t port() const;
    // The next connection, or nullopt after timeout_s
    std::optional<TcpSocket> accept(double timeout_s);
    // Ends the waiting accept() and, for good, every later one that finds no connection
    void wake();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::net
