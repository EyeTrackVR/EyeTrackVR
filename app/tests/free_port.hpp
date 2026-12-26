#pragma once
#include <atomic>
#include <cstdint>
#include <random>
#include <system_error>

#include "platform/net.hpp"

namespace etvr {

// Below the ports the system hands out, so that no other program takes it before the test binds it. A new one with each call
inline uint16_t free_udp_port() {
    static std::atomic<unsigned> next{std::random_device{}() % 10000};
    for (int tries = 1;; ++tries) {
        const auto port = static_cast<uint16_t>(20000 + next++ % 10000);
        try {
            net::UdpSocket().bind(net::kLoopback, port);
            return port;
        } catch (const std::system_error&) {
            if (tries == 100) throw;
        }
    }
}

}  // namespace etvr
