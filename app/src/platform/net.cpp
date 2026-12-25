#ifdef _WIN32
#include "platform/win_util.hpp"

#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <system_error>
#include <utility>

#include "core/clock.hpp"
#include "platform/net.hpp"

namespace etvr::net {
namespace {

// ---- One interface over Winsock and POSIX

#ifdef _WIN32
using Socket = SOCKET;
using SockLen = int;
constexpr Socket kNone = INVALID_SOCKET;
constexpr int kNoSignal = 0;

int last_error() { return WSAGetLastError(); }
bool would_block(int code) { return code == WSAEWOULDBLOCK; }
bool interrupted(int code) { return code == WSAEINTR; }
// A send that met no listener, reported by a later receive
bool unreachable(int code) { return code == WSAECONNRESET || code == WSAENETRESET || code == WSAECONNREFUSED; }
int poll_sockets(pollfd* fds, size_t count, int timeout_ms) { return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms); }
void close_socket(Socket socket) { closesocket(socket); }
constexpr int kShutBoth = SD_BOTH, kShutSend = SD_SEND;

// Names as Unicode: the plain functions take and give the system's code page
using AddrInfo = ADDRINFOW;
int find_addresses(const std::string& host, uint16_t port, const AddrInfo& hints, AddrInfo** found) {
    return GetAddrInfoW(host.empty() ? nullptr : win::wide(host).c_str(), std::to_wstring(port).c_str(), &hints, found);
}
void free_addresses(AddrInfo* found) { FreeAddrInfoW(found); }

std::error_code error_code(int code) {
    static constexpr std::pair<int, std::errc> kKnown[] = {
        {WSAEADDRINUSE, std::errc::address_in_use},
        {WSAEACCES, std::errc::permission_denied},
        {WSAEADDRNOTAVAIL, std::errc::address_not_available},
        {WSAECONNREFUSED, std::errc::connection_refused},
        {WSAECONNRESET, std::errc::connection_reset},
        {WSAECONNABORTED, std::errc::connection_aborted},
        {WSAETIMEDOUT, std::errc::timed_out},
        {WSAEHOSTUNREACH, std::errc::host_unreachable},
        {WSAENETUNREACH, std::errc::network_unreachable},
        {WSAENETDOWN, std::errc::network_down},
        {WSAEMSGSIZE, std::errc::message_size},
        {WSAENOBUFS, std::errc::no_buffer_space},
        {WSAENOTCONN, std::errc::not_connected},
        {WSAESHUTDOWN, std::errc::broken_pipe},
        {WSAEINVAL, std::errc::invalid_argument},
        {WSAEFAULT, std::errc::bad_address},
        {WSAEMFILE, std::errc::too_many_files_open},
        {WSAEAFNOSUPPORT, std::errc::address_family_not_supported},
    };
    for (const auto& [known, condition] : kKnown) {
        if (known == code) return std::make_error_code(condition);
    }
    return {code, std::system_category()};
}

void start_up() {
    static const int started = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (started != 0) throw std::system_error(error_code(started), "sockets");
}

void set_non_blocking(Socket socket) {
    u_long on = 1;
    ioctlsocket(socket, FIONBIO, &on);
}
Socket open_socket(int family, int type) {
    start_up();
    const Socket socket = WSASocketW(family, type, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket == kNone) return kNone;
    set_non_blocking(socket);
    if (type == SOCK_DGRAM) {
        constexpr DWORD kUdpConnReset = _WSAIOW(IOC_VENDOR, 12);  // SIO_UDP_CONNRESET, which not every SDK names
        BOOL off = FALSE;
        DWORD size = 0;
        WSAIoctl(socket, kUdpConnReset, &off, sizeof(off), nullptr, 0, &size, nullptr, nullptr);
    }
    return socket;
}
#else
using Socket = int;
using SockLen = socklen_t;
constexpr Socket kNone = -1;
#ifdef __APPLE__
constexpr int kNoSignal = 0;  // SO_NOSIGPIPE instead
#else
constexpr int kNoSignal = MSG_NOSIGNAL;
#endif

int last_error() { return errno; }
bool would_block(int code) { return code == EAGAIN || code == EWOULDBLOCK; }
bool interrupted(int code) { return code == EINTR; }
bool unreachable(int code) { return code == ECONNREFUSED; }
int poll_sockets(pollfd* fds, size_t count, int timeout_ms) { return ::poll(fds, static_cast<nfds_t>(count), timeout_ms); }
void close_socket(Socket socket) { ::close(socket); }
constexpr int kShutBoth = SHUT_RDWR, kShutSend = SHUT_WR;
using AddrInfo = addrinfo;
int find_addresses(const std::string& host, uint16_t port, const AddrInfo& hints, AddrInfo** found) {
    return getaddrinfo(host.empty() ? nullptr : host.c_str(), std::to_string(port).c_str(), &hints, found);
}
void free_addresses(AddrInfo* found) { freeaddrinfo(found); }
std::error_code error_code(int code) { return {code, std::generic_category()}; }
void start_up() {}

void set_non_blocking(Socket socket) {
    fcntl(socket, F_SETFL, fcntl(socket, F_GETFL) | O_NONBLOCK);
    fcntl(socket, F_SETFD, FD_CLOEXEC);
#ifdef __APPLE__
    const int on = 1;
    setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
}
Socket open_socket(int family, int type) {
#ifdef __APPLE__
    const Socket socket = ::socket(family, type, 0);
#else
    const Socket socket = ::socket(family, type | SOCK_CLOEXEC, 0);
#endif
    if (socket != kNone) set_non_blocking(socket);
    return socket;
}
#endif

[[noreturn]] void fail(const char* what, int code = last_error()) { throw std::system_error(error_code(code), what); }
[[noreturn]] void fail(const char* what, std::errc condition) { throw std::system_error(std::make_error_code(condition), what); }

// Owns a socket
class Handle {
public:
    Handle() = default;
    explicit Handle(Socket socket) : socket_(socket) {}
    ~Handle() { reset(); }
    Handle(Handle&& other) noexcept : socket_(std::exchange(other.socket_, kNone)) {}
    Handle& operator=(Handle&& other) noexcept {
        std::swap(socket_, other.socket_);
        return *this;
    }
    Socket get() const { return socket_; }
    void reset() {
        if (socket_ != kNone) close_socket(std::exchange(socket_, kNone));
    }

private:
    Socket socket_ = kNone;
};

Handle open(int family, int type) {
    Handle socket(open_socket(family, type));
    if (socket.get() == kNone) fail("socket");
    return socket;
}

template <class T>
void set_option(Socket socket, int level, int name, const T& value, const char* what) {
    if (setsockopt(socket, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) != 0) fail(what);
}

struct Address {
    sockaddr_storage storage{};
    SockLen size = sizeof(sockaddr_storage);
    sockaddr* get() { return reinterpret_cast<sockaddr*>(&storage); }
    const sockaddr* get() const { return reinterpret_cast<const sockaddr*>(&storage); }
};

std::string numeric(const sockaddr* address) {
    char text[NI_MAXHOST] = {};
    if (address->sa_family == AF_INET) {
        inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(address)->sin_addr, text, sizeof(text));
    } else {  // with the zone of a link-local address
        getnameinfo(address, sizeof(sockaddr_in6), text, sizeof(text), nullptr, 0, NI_NUMERICHOST);
    }
    return text;
}

Endpoint endpoint(const Address& address) {
    const auto port = address.storage.ss_family == AF_INET6 ? reinterpret_cast<const sockaddr_in6*>(&address.storage)->sin6_port
                                                            : reinterpret_cast<const sockaddr_in*>(&address.storage)->sin_port;
    return {numeric(address.get()), ntohs(port)};
}

Endpoint local_endpoint(Socket socket) {
    Address address;
    if (getsockname(socket, address.get(), &address.size) != 0) fail("getsockname");
    return endpoint(address);
}

std::vector<Address> look_up(const std::string& host, uint16_t port, int family, int type, int flags) {
    start_up();
    AddrInfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = type;
    hints.ai_flags = flags;
    AddrInfo* found = nullptr;
    std::vector<Address> addresses;
    if (find_addresses(host, port, hints, &found) != 0) return addresses;
    for (const AddrInfo* info = found; info; info = info->ai_next) {
        Address address;
        std::memcpy(&address.storage, info->ai_addr, info->ai_addrlen);
        address.size = static_cast<SockLen>(info->ai_addrlen);
        addresses.push_back(address);
    }
    free_addresses(found);
    return addresses;
}

Address parse(const Endpoint& endpoint) {
    Address address;
    auto* v4 = reinterpret_cast<sockaddr_in*>(&address.storage);
    if (inet_pton(AF_INET, endpoint.address.c_str(), &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        v4->sin_port = htons(endpoint.port);
        address.size = sizeof(sockaddr_in);
        return address;
    }
    const auto found = endpoint.address.empty()
                           ? std::vector<Address>()
                           : look_up(endpoint.address, endpoint.port, AF_UNSPEC, SOCK_DGRAM, AI_NUMERICHOST | AI_NUMERICSERV);
    if (found.empty()) fail("not a numeric address", std::errc::invalid_argument);
    return found[0];
}

in_addr parse_ipv4(const std::string& text) {
    in_addr address{};
    if (inet_pton(AF_INET, text.c_str(), &address) != 1) fail("not an IPv4 address", std::errc::invalid_argument);
    return address;
}

// Binds to a number or a name; "" is every address
void bind_to(Socket socket, int family, const std::string& address, uint16_t port) {
    const auto found = look_up(address, port, family, SOCK_DGRAM, AI_PASSIVE | AI_NUMERICSERV);
    if (found.empty()) fail("bind", std::errc::address_not_available);
    if (::bind(socket, found[0].get(), found[0].size) != 0) fail("bind");
}

double deadline_after(double timeout_s) { return timeout_s < 0 ? std::numeric_limits<double>::infinity() : now_s() + timeout_s; }
int left_ms(double deadline) {
    const double left = deadline - now_s();
    if (left <= 0) return 0;
    return static_cast<int>(std::ceil(std::min(left * 1000.0, 1e9)));  // capped: the callers look at the clock again
}

// Wakes a thread that waits in poll(): a pipe, or on Windows, where poll() only takes sockets, a socket sending to itself
class Waker {
public:
    Waker() {
#ifdef _WIN32
        socket_ = open(AF_INET, SOCK_DGRAM);
        bind_to(socket_.get(), AF_INET, kLoopback, 0);
        const Address own = parse(local_endpoint(socket_.get()));
        if (::connect(socket_.get(), own.get(), own.size) != 0) fail("connect");
#else
        int ends[2];
        if (pipe(ends) != 0) fail("pipe");
        read_ = Handle(ends[0]);
        write_ = Handle(ends[1]);
        for (const int end : ends) {
            fcntl(end, F_SETFL, O_NONBLOCK);
            fcntl(end, F_SETFD, FD_CLOEXEC);
        }
#endif
    }
    // For good: nothing takes the byte out again
    void wake() {
#ifdef _WIN32
        ::send(socket_.get(), "x", 1, 0);
#else
        if (::write(write_.get(), "x", 1) < 0) return;  // full: it is awake already
#endif
    }
    Socket socket() const {
#ifdef _WIN32
        return socket_.get();
#else
        return read_.get();
#endif
    }

private:
#ifdef _WIN32
    Handle socket_;
#else
    Handle read_, write_;
#endif
};

// Waits until the socket is ready, woken, or time is up (false)
bool wait_for(Socket socket, short events, const Waker& waker, double deadline) {
    for (;;) {
        pollfd fds[2]{};
        fds[0].fd = socket;
        fds[0].events = events;
        fds[1].fd = waker.socket();
        fds[1].events = POLLIN;
        const int ready = poll_sockets(fds, 2, left_ms(deadline));
        if (ready > 0) return true;
        if (ready < 0 && !interrupted(last_error())) fail("poll");
        if (now_s() >= deadline) return false;
    }
}

}  // namespace

// ---- Names

std::string host_name() {
#ifdef _WIN32
    wchar_t name[256] = {};
    DWORD size = static_cast<DWORD>(std::size(name));
    return GetComputerNameExW(ComputerNamePhysicalDnsHostname, name, &size) ? win::utf8(name) : "";
#else
    char name[256] = {};
    return gethostname(name, sizeof(name) - 1) == 0 ? name : "";
#endif
}

std::vector<std::string> resolve(const std::string& host, bool any_family) {
    std::vector<std::string> addresses;
    if (host.empty()) return addresses;
    for (const Address& address : look_up(host, 0, any_family ? AF_UNSPEC : AF_INET, SOCK_STREAM, 0)) {
        std::string text = numeric(address.get());
        if (std::find(addresses.begin(), addresses.end(), text) == addresses.end()) addresses.push_back(std::move(text));
    }
    return addresses;
}

std::vector<std::string> local_addresses() {
    std::vector<std::string> addresses = resolve(host_name());
    try {
        // Connecting a UDP socket sends nothing; it only picks the adapter
        const Handle socket = open(AF_INET, SOCK_DGRAM);
        const Address lan = parse({"10.255.255.255", 1});
        if (::connect(socket.get(), lan.get(), lan.size) == 0) addresses.push_back(local_endpoint(socket.get()).address);
    } catch (const std::system_error&) {  // no network
    }
    std::sort(addresses.begin(), addresses.end());
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    addresses.erase(std::remove_if(addresses.begin(), addresses.end(),
                                   [](const std::string& a) { return a.rfind("127.", 0) == 0 || a == "0.0.0.0"; }),
                    addresses.end());
    return addresses;
}

bool is_ipv4(std::string_view text) {
    in_addr address{};
    return text.find('\0') == std::string_view::npos && inet_pton(AF_INET, std::string(text).c_str(), &address) == 1;
}

bool is_loopback(std::string_view address) { return address == "::1" || (address.substr(0, 4) == "127." && is_ipv4(address)); }

// ---- UDP

namespace {
constexpr double kSendS = 1.0;  // a datagram an adapter won't take by then is lost, as on the wire
constexpr int kMostRefused = 10;  // tries of a datagram while the system says that nobody listens
}

struct UdpSocket::Impl {
    Handle socket;
    const int family;
    bool connected = false;
    Waker waker;
    std::atomic<bool> closed{false}, woken{false};
    std::shared_mutex in_use;  // shared by every call, taken whole to close: a descriptor is never closed under a call
    std::vector<char> buffer = std::vector<char>(65536);  // the largest datagram there is

    explicit Impl(bool ipv6) : socket(open(ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM)), family(ipv6 ? AF_INET6 : AF_INET) {}

    void check_open() const {
        if (closed) fail("the socket is closed", std::errc::bad_file_descriptor);
    }
};

UdpSocket::UdpSocket(bool ipv6) : impl_(std::make_unique<Impl>(ipv6)) {}
UdpSocket::~UdpSocket() = default;
UdpSocket::UdpSocket(UdpSocket&&) noexcept = default;
UdpSocket& UdpSocket::operator=(UdpSocket&&) noexcept = default;

void UdpSocket::bind(const std::string& address, uint16_t port) { bind_to(impl_->socket.get(), impl_->family, address, port); }

Endpoint UdpSocket::local() const { return local_endpoint(impl_->socket.get()); }

void UdpSocket::connect(const Endpoint& to) {
    const Address address = parse(to);
    if (::connect(impl_->socket.get(), address.get(), address.size) != 0) fail("connect");
    impl_->connected = true;
}

void UdpSocket::send_to(const Endpoint& to, std::string_view data) {
    const Address address = impl_->connected ? Address{} : parse(to);
    const double deadline = deadline_after(kSendS);
    std::shared_lock lock(impl_->in_use);
    for (int refused = 0;;) {
        impl_->check_open();
        const auto sent = impl_->connected ? ::send(impl_->socket.get(), data.data(), static_cast<int>(data.size()), kNoSignal)
                                           : ::sendto(impl_->socket.get(), data.data(), static_cast<int>(data.size()), kNoSignal,
                                                      address.get(), address.size);
        if (sent >= 0) return;
        const int code = last_error();
        if (would_block(code)) {
            const bool give_up = impl_->woken || !wait_for(impl_->socket.get(), POLLOUT, impl_->waker, deadline);
            if (give_up && !impl_->closed) fail("sendto", std::errc::timed_out);
        } else if (unreachable(code)) {  // about a packet before, and this one was not sent
            if (++refused == kMostRefused) return;
        } else if (!interrupted(code)) {
            fail("sendto", code);
        }
    }
}

std::optional<Datagram> UdpSocket::receive(double timeout_s) {
    const double deadline = deadline_after(std::max(0.0, timeout_s));
    std::shared_lock lock(impl_->in_use);
    for (;;) {
        impl_->check_open();
        Address from;
        const auto size = ::recvfrom(impl_->socket.get(), impl_->buffer.data(), static_cast<int>(impl_->buffer.size()), 0, from.get(), &from.size);
        if (size >= 0) return Datagram{std::string(impl_->buffer.data(), static_cast<size_t>(size)), endpoint(from)};
        const int code = last_error();
        if (would_block(code)) {
            if ((impl_->woken && !impl_->closed) || !wait_for(impl_->socket.get(), POLLIN, impl_->waker, deadline)) return std::nullopt;
        } else if (!interrupted(code) && !unreachable(code)) {
            fail("recvfrom", code);
        }
    }
}

void UdpSocket::wake() {
    impl_->woken = true;
    impl_->waker.wake();
}

void UdpSocket::close() {
    if (impl_->closed.exchange(true)) return;
    impl_->waker.wake();
    std::unique_lock lock(impl_->in_use);
    impl_->socket.reset();
}

void UdpSocket::set_broadcast(bool on) { set_option(impl_->socket.get(), SOL_SOCKET, SO_BROADCAST, int{on}, "SO_BROADCAST"); }

void UdpSocket::set_reuse_address() {
    set_option(impl_->socket.get(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
#ifdef SO_REUSEPORT
    const int on = 1;
    setsockopt(impl_->socket.get(), SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));  // not on every kernel
#endif
}

void UdpSocket::join_multicast(const std::string& group, const std::string& interface_address) {
    ip_mreq request{};
    request.imr_multiaddr = parse_ipv4(group);
    request.imr_interface = parse_ipv4(interface_address);
    set_option(impl_->socket.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, request, "IP_ADD_MEMBERSHIP");
}
void UdpSocket::set_multicast_interface(const std::string& interface_address) {
    set_option(impl_->socket.get(), IPPROTO_IP, IP_MULTICAST_IF, parse_ipv4(interface_address), "IP_MULTICAST_IF");
}
void UdpSocket::set_multicast_loop(bool on) {
    set_option(impl_->socket.get(), IPPROTO_IP, IP_MULTICAST_LOOP, int{on}, "IP_MULTICAST_LOOP");
}
void UdpSocket::set_multicast_ttl(int ttl) { set_option(impl_->socket.get(), IPPROTO_IP, IP_MULTICAST_TTL, ttl, "IP_MULTICAST_TTL"); }

std::vector<size_t> wait_readable(const std::vector<const UdpSocket*>& sockets, double timeout_s) {
    const double deadline = deadline_after(std::max(0.0, timeout_s));
    std::vector<pollfd> fds(sockets.size());
    std::vector<size_t> readable;
    if (sockets.empty()) {
        sleep_s(timeout_s);
        return readable;
    }
    for (size_t i = 0; i < sockets.size(); ++i) {
        fds[i].fd = sockets[i]->impl_->socket.get();
        fds[i].events = POLLIN;
    }
    for (;;) {
        const int ready = poll_sockets(fds.data(), fds.size(), left_ms(deadline));
        if (ready < 0 && !interrupted(last_error())) fail("poll");
        for (size_t i = 0; ready > 0 && i < fds.size(); ++i) {
            if (fds[i].revents) readable.push_back(i);
        }
        if (!readable.empty() || now_s() >= deadline) return readable;
    }
}

// ---- TCP

struct TcpSocket::Impl {
    Handle socket;
    Waker waker;
    std::atomic<bool> stopped{false};
    std::mutex sending;
    // Received and not yet read: [begin, end)
    std::vector<char> buffer = std::vector<char>(65536);
    size_t begin = 0, end = 0;

    explicit Impl(Handle connected) : socket(std::move(connected)) {}

    size_t held() const { return end - begin; }

    // Up to size bytes into out as soon as some arrive; 0 at the end of the connection
    size_t receive(char* out, size_t size, double timeout_s) {
        const double deadline = deadline_after(timeout_s);
        for (;;) {
            if (stopped) return 0;
            const auto count = ::recv(socket.get(), out, static_cast<int>(std::min<size_t>(size, INT_MAX)), 0);
            if (count >= 0) return static_cast<size_t>(count);
            const int code = last_error();
            if (would_block(code)) {
                if (!wait_for(socket.get(), POLLIN, waker, deadline)) fail("recv", std::errc::timed_out);
            } else if (!interrupted(code)) {
                if (stopped) return 0;
                fail("recv", code);
            }
        }
    }

    // Adds to the buffer; false at the end of the connection
    bool fill(double timeout_s) {
        if (begin == end) begin = end = 0;
        if (begin > 0 && buffer.size() - end < buffer.size() / 4) {
            std::memmove(buffer.data(), buffer.data() + begin, held());
            end -= begin;
            begin = 0;
        }
        if (end == buffer.size()) buffer.resize(buffer.size() * 2);
        const size_t count = receive(buffer.data() + end, buffer.size() - end, timeout_s);
        end += count;
        return count > 0;
    }

    size_t take(char* out, size_t size) {
        const size_t count = std::min(size, held());
        std::memcpy(out, buffer.data() + begin, count);
        begin += count;
        return count;
    }
};

TcpSocket::TcpSocket(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TcpSocket::~TcpSocket() = default;
TcpSocket::TcpSocket(TcpSocket&&) noexcept = default;
TcpSocket& TcpSocket::operator=(TcpSocket&&) noexcept = default;

namespace {

// 0, or the error of a connection attempt that has timeout_s to succeed
int connect_socket(Socket socket, const Address& address, double timeout_s) {
    if (::connect(socket, address.get(), address.size) == 0) return 0;
    const int code = last_error();
#ifdef _WIN32
    if (!would_block(code)) return code;
    // WSAPoll() misses failed connections on older Windows 10
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(socket, &writable);
    FD_SET(socket, &failed);
    const int ms = left_ms(now_s() + timeout_s);
    timeval wait{ms / 1000, ms % 1000 * 1000};
    const int ready = select(0, nullptr, &writable, &failed, &wait);
    if (ready < 0) return last_error();
    if (ready == 0) return WSAETIMEDOUT;
#else
    if (code != EINPROGRESS && !interrupted(code)) return code;
    const double deadline = now_s() + timeout_s;
    for (;;) {
        pollfd fd{socket, POLLOUT, 0};
        const int ready = ::poll(&fd, 1, left_ms(deadline));
        if (ready > 0) break;
        if (ready < 0 && errno != EINTR) return errno;
        if (now_s() >= deadline) return ETIMEDOUT;
    }
#endif
    int result = 0;
    SockLen size = sizeof(result);
    if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&result), &size) != 0) return last_error();
    return result;
}

}  // namespace

TcpSocket TcpSocket::connect(const std::string& host, uint16_t port, double timeout_s) {
    const auto addresses = host.empty() ? std::vector<Address>() : look_up(host, port, AF_UNSPEC, SOCK_STREAM, 0);
    if (addresses.empty()) fail("unknown host", std::errc::host_unreachable);
    int code = 0;
    for (const Address& address : addresses) {  // each gets the whole time, as in socket.create_connection
        Handle socket(open_socket(address.storage.ss_family, SOCK_STREAM));
        if (socket.get() == kNone) {
            code = last_error();
            continue;
        }
        code = connect_socket(socket.get(), address, std::max(0.0, timeout_s));
        if (code == 0) return TcpSocket(std::make_unique<Impl>(std::move(socket)));
    }
    fail("connect", code);
}

void TcpSocket::set_no_delay(bool on) { set_option(impl_->socket.get(), IPPROTO_TCP, TCP_NODELAY, int{on}, "TCP_NODELAY"); }

void TcpSocket::send_all(std::string_view data) {
    std::lock_guard lock(impl_->sending);
    while (!data.empty()) {
        if (impl_->stopped) fail("the connection is closed", std::errc::broken_pipe);
        const auto sent = ::send(impl_->socket.get(), data.data(), static_cast<int>(std::min<size_t>(data.size(), INT_MAX)), kNoSignal);
        if (sent >= 0) {
            data.remove_prefix(static_cast<size_t>(sent));
            continue;
        }
        const int code = last_error();
        if (would_block(code)) {
            wait_for(impl_->socket.get(), POLLOUT, impl_->waker, deadline_after(-1));
        } else if (!interrupted(code)) {
            fail("send", code);
        }
    }
}

std::string TcpSocket::read_some(size_t max, double timeout_s) {
    if (impl_->held() == 0 && (max == 0 || !impl_->fill(timeout_s))) return "";
    std::string data(std::min(max, impl_->held()), '\0');
    impl_->take(data.data(), data.size());
    return data;
}

bool TcpSocket::read_exact(void* out, size_t size, double timeout_s) {
    auto* target = static_cast<char*>(out);
    // Small reads go through the buffer, large ones past it
    if (size <= impl_->buffer.size() / 2) {
        while (impl_->held() < size) {
            if (!impl_->fill(timeout_s)) return false;
        }
        impl_->take(target, size);
        return true;
    }
    size_t done = impl_->take(target, size);
    try {
        while (done < size) {
            const size_t count = impl_->receive(target + done, size - done, timeout_s);
            if (count == 0) return false;
            done += count;
        }
    } catch (const std::system_error&) {  // the next read starts over with what came so far
        if (impl_->buffer.size() < done) impl_->buffer.resize(done);
        std::memcpy(impl_->buffer.data(), target, done);
        impl_->begin = 0;
        impl_->end = done;
        throw;
    }
    return true;
}

bool TcpSocket::read_line(std::string& line, double timeout_s, size_t max) {
    for (size_t searched = 0;;) {
        const char* start = impl_->buffer.data() + impl_->begin;
        const auto* end = static_cast<const char*>(std::memchr(start + searched, '\n', impl_->held() - searched));
        const size_t length = end ? static_cast<size_t>(end - start) : impl_->held();
        if (length > max) fail("the line is too long", std::errc::message_size);
        if (end) {
            line.assign(start, length);
            impl_->begin += length + 1;
            return true;
        }
        searched = impl_->held();
        if (!impl_->fill(timeout_s)) return false;
    }
}

void TcpSocket::shutdown_send() { ::shutdown(impl_->socket.get(), kShutSend); }

void TcpSocket::shutdown() {
    if (impl_->stopped.exchange(true)) return;
    ::shutdown(impl_->socket.get(), kShutBoth);
    impl_->waker.wake();
}

struct TcpListener::Impl {
    Handle socket;
    Waker waker;
    std::atomic<bool> woken{false};
};

TcpListener::TcpListener(const std::string& address, uint16_t port, int backlog) : impl_(std::make_unique<Impl>()) {
    const int family = address.find(':') == std::string::npos ? AF_INET : AF_INET6;
    impl_->socket = open(family, SOCK_STREAM);
#ifndef _WIN32  // there it would let two programs take one port
    set_option(impl_->socket.get(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
#endif
    bind_to(impl_->socket.get(), family, address, port);
    if (::listen(impl_->socket.get(), backlog) != 0) fail("listen");
}
TcpListener::~TcpListener() = default;
TcpListener::TcpListener(TcpListener&&) noexcept = default;
TcpListener& TcpListener::operator=(TcpListener&&) noexcept = default;

uint16_t TcpListener::port() const { return local_endpoint(impl_->socket.get()).port; }

std::optional<TcpSocket> TcpListener::accept(double timeout_s) {
    const double deadline = deadline_after(std::max(0.0, timeout_s));
    for (;;) {
        Handle accepted(::accept(impl_->socket.get(), nullptr, nullptr));
        if (accepted.get() != kNone) {
            set_non_blocking(accepted.get());
            return TcpSocket(std::make_unique<TcpSocket::Impl>(std::move(accepted)));
        }
        const int code = last_error();
#ifdef _WIN32
        const bool gone = code == WSAECONNRESET;
#else
        const bool gone = code == ECONNABORTED;
#endif
        if (would_block(code)) {
            if (impl_->woken || !wait_for(impl_->socket.get(), POLLIN, impl_->waker, deadline)) return std::nullopt;
        } else if (!interrupted(code) && !gone) {  // gone: that caller hung up before it was let in
            fail("accept", code);
        }
    }
}

void TcpListener::wake() {
    impl_->woken = true;
    impl_->waker.wake();
}

}  // namespace etvr::net
