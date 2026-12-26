#include <atomic>
#include <chrono>
#include <thread>

#include "core/clock.hpp"
#include "doctest.h"
#include "platform/net.hpp"

using namespace etvr;
using net::TcpListener;
using net::TcpSocket;
using net::UdpSocket;

namespace {

template <class F>
std::error_code error_of(F&& action) {
    try {
        action();
    } catch (const std::system_error& e) {
        return e.code();
    }
    return {};
}

struct Pair {
    TcpListener listener;
    TcpSocket client = TcpSocket::connect(net::kLoopback, listener.port(), 5);
    TcpSocket server = listener.accept(5).value();
};

}  // namespace

TEST_CASE("datagrams arrive whole, with their sender") {
    UdpSocket a, b;
    a.bind(net::kLoopback, 0);
    b.bind(net::kLoopback, 0);
    CHECK_FALSE(b.receive(0));
    const std::string large(9000, 'x');
    a.send_to(b.local(), "hello");
    a.send_to(b.local(), "");
    a.send_to(b.local(), large);
    const auto first = b.receive(5);
    REQUIRE(first);
    CHECK(first->data == "hello");
    CHECK(first->from == a.local());
    CHECK(b.receive(5).value().data.empty());
    CHECK(b.receive(5).value().data == large);
    const double start = now_s();
    CHECK_FALSE(b.receive(0.05));
    CHECK(now_s() - start >= 0.049);
}

TEST_CASE("IPv6 datagrams, where the system has it") {
    if (net::resolve("::1", true).empty()) return;
    UdpSocket a(true), b(true);
    if (error_of([&] { b.bind("::1", 0); })) return;
    CHECK(b.local().address == "::1");
    a.send_to(b.local(), "six");
    CHECK(b.receive(5).value().data == "six");
}

TEST_CASE("a port that is taken, and an address that is none, are told apart") {
    UdpSocket a, b;
    a.bind(net::kLoopback, 0);
    CHECK(error_of([&] { b.bind(net::kLoopback, a.local().port); }) == std::errc::address_in_use);
    CHECK(error_of([&] { a.send_to({"not an address", 1}, "x"); }) == std::errc::invalid_argument);
    CHECK(error_of([&] { a.join_multicast("group", "0.0.0.0"); }) == std::errc::invalid_argument);
}

TEST_CASE("sending where nobody listens doesn't break the next receive") {
    UdpSocket a, gone, b;
    a.bind(net::kLoopback, 0);
    b.bind(net::kLoopback, 0);
    gone.bind(net::kLoopback, 0);
    const net::Endpoint nobody = gone.local();
    gone.close();
    a.send_to(nobody, "x");
    CHECK_FALSE(a.receive(0.05));
    b.send_to(a.local(), "still here");
    CHECK(a.receive(5).value().data == "still here");
}

TEST_CASE("a connected socket loses nothing when the listener comes back") {
    UdpSocket a, listener;
    listener.bind(net::kLoopback, 0);
    const net::Endpoint to = listener.local();
    a.connect(to);
    a.send_to(to, "one");
    CHECK(listener.receive(5).value().data == "one");
    listener.close();
    for (int i = 0; i < 2; ++i) {
        a.send_to(to, "nobody");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));  // until the system says so
    }
    UdpSocket next;
    next.bind(net::kLoopback, to.port);
    a.send_to(to, "two");
    a.send_to(to, "three");
    CHECK(next.receive(5).value().data == "two");
    CHECK(next.receive(5).value().data == "three");
}

TEST_CASE("close wakes a receive on another thread and frees the port") {
    UdpSocket socket;
    socket.bind(net::kLoopback, 0);
    const uint16_t port = socket.local().port;
    std::error_code code;
    std::thread reader([&] { code = error_of([&] { socket.receive(30); }); });
    sleep_s(0.05);
    const double start = now_s();
    socket.close();
    reader.join();
    CHECK(now_s() - start < 5);
    CHECK(code);
    CHECK(error_of([&] { socket.send_to({net::kLoopback, 9}, "x"); }));
    UdpSocket next;
    CHECK_NOTHROW(next.bind(net::kLoopback, port));
}

TEST_CASE("wake ends a wait without closing the socket") {
    UdpSocket receiver, sender;
    receiver.bind(net::kLoopback, 0);
    TcpListener listener;
    std::thread reader([&] { CHECK_FALSE(receiver.receive(30)); });
    std::thread door([&] { CHECK_FALSE(listener.accept(30)); });
    sleep_s(0.05);
    const double start = now_s();
    receiver.wake();
    listener.wake();
    reader.join();
    door.join();
    CHECK_FALSE(receiver.receive(30));
    CHECK_FALSE(listener.accept(30));
    CHECK(now_s() - start < 5);
    // What is here still comes in
    sender.send_to(receiver.local(), "last");
    REQUIRE(net::wait_readable({&receiver}, 5) == std::vector<size_t>{0});
    const auto last = receiver.receive(0);
    REQUIRE(last);
    CHECK(last->data == "last");
}

TEST_CASE("wait_readable tells which sockets have something") {
    UdpSocket a, b, c;
    for (UdpSocket* s : {&a, &b, &c}) s->bind(net::kLoopback, 0);
    CHECK(net::wait_readable({&a, &b, &c}, 0.01).empty());
    a.send_to(b.local(), "x");
    a.send_to(c.local(), "x");
    sleep_s(0.05);
    CHECK(net::wait_readable({&a, &b, &c}, 5) == std::vector<size_t>{1, 2});
}

TEST_CASE("multicast on this PC") {
    UdpSocket receiver, sender;
    receiver.set_reuse_address();
    receiver.bind("", 0);
    if (error_of([&] {  // a machine without a network may refuse
            receiver.join_multicast("224.0.0.251", net::kLoopback);
            sender.set_multicast_interface(net::kLoopback);
        })) {
        return;
    }
    sender.set_multicast_loop(true);
    sender.set_multicast_ttl(1);
    if (error_of([&] { sender.send_to({"224.0.0.251", receiver.local().port}, "who"); })) return;
    const auto packet = receiver.receive(2);
    REQUIRE(packet);
    CHECK(packet->data == "who");
}

TEST_CASE("TCP lines, exact blocks and the rest share one stream") {
    Pair pair;
    pair.client.set_no_delay(true);
    const std::string large(300'000, 'z');
    std::thread writer([&] {
        pair.client.send_all("first\r\nsecond\n");
        pair.client.send_all("12345");
        pair.client.send_all(large);
        pair.client.send_all("tail without an end");
        pair.client.shutdown_send();
    });
    std::string line;
    CHECK(pair.server.read_line(line, 5));
    CHECK(line == "first\r");
    CHECK(pair.server.read_line(line, 5));
    CHECK(line == "second");
    std::string block(5, ' ');
    CHECK(pair.server.read_exact(block.data(), block.size(), 5));
    CHECK(block == "12345");
    std::string got(large.size(), ' ');
    CHECK(pair.server.read_exact(got.data(), got.size(), 5));
    CHECK(got == large);
    CHECK(pair.server.read_some(4, 5) == "tail");
    CHECK_FALSE(pair.server.read_line(line, 5));
    writer.join();
    pair.server.send_all("answer");  // the other direction stays open
    CHECK(pair.client.read_some(100, 5) == "answer");
}

TEST_CASE("a read that times out keeps what came for the next one") {
    Pair pair;
    const auto times_out = [](auto&& read) { CHECK(error_of(read) == std::errc::timed_out); };
    std::string line, block(100'000, ' ');
    pair.client.send_all("ab");
    times_out([&] { pair.server.read_line(line, 0.05); });
    pair.client.send_all("c\n");
    CHECK(pair.server.read_line(line, 5));
    CHECK(line == "abc");
    pair.client.send_all(std::string(60'000, 'x'));
    times_out([&] { pair.server.read_exact(block.data(), block.size(), 0.05); });
    pair.client.send_all(std::string(40'000, 'y'));
    CHECK(pair.server.read_exact(block.data(), block.size(), 5));
    CHECK(block == std::string(60'000, 'x') + std::string(40'000, 'y'));
    times_out([&] { pair.server.read_some(1, 0.05); });
    pair.client.send_all("0123456789\n");
    CHECK(error_of([&] { pair.server.read_line(line, 5, 5); }) == std::errc::message_size);
}

TEST_CASE("shutdown ends a blocked read and a blocked send") {
    Pair pair;
    std::atomic<bool> ended{false};
    std::thread reader([&] {
        char byte;
        ended = !pair.server.read_exact(&byte, 1, -1);
    });
    std::error_code code;
    std::thread writer([&] {
        const std::string block(1'000'000, 'x');
        code = error_of([&] {
            for (;;) pair.client.send_all(block);  // Windows takes a single one whole, whatever its size
        });
    });
    sleep_s(0.05);
    pair.client.shutdown();
    writer.join();
    CHECK(code);
    pair.server.shutdown();
    reader.join();
    CHECK(pair.client.read_some(10, 5).empty());
}

TEST_CASE("a connection that can't be made says why") {
    uint16_t port = 0;
    {
        TcpListener listener;
        port = listener.port();
        CHECK_FALSE(listener.accept(0.01));
    }
    CHECK(error_of([&] { TcpSocket::connect(net::kLoopback, port, 5); }) == std::errc::connection_refused);
    CHECK(error_of([&] { TcpSocket::connect("", port, 5); }) == std::errc::host_unreachable);
}

TEST_CASE("addresses and names") {
    CHECK(net::is_loopback("127.0.0.1"));
    CHECK(net::is_loopback("::1"));
    CHECK_FALSE(net::is_loopback("192.168.1.127"));
    CHECK_FALSE(net::is_loopback("127.example.com"));
    CHECK(net::is_ipv4("192.168.1.20"));
    for (const char* text : {"", "192.168.1", "192.168.1.256", "::1", "localhost", "1.2.3.4 "}) CHECK_FALSE(net::is_ipv4(text));
    CHECK(net::resolve("127.0.0.1") == std::vector<std::string>{"127.0.0.1"});
    CHECK(net::resolve("").empty());
    CHECK_FALSE(net::host_name().empty());
    for (const std::string& address : net::local_addresses()) {
        CHECK(net::is_ipv4(address));
        CHECK(!address.starts_with("127."));
    }
}
