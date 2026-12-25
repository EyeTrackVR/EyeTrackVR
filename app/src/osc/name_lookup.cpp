#include "osc/name_lookup.hpp"

#include <atomic>
#include <exception>
#include <memory>
#include <thread>
#include <utility>

namespace etvr {
namespace {

std::vector<std::string> addresses_from(const AddressLookup& lookup) {
    try {
        return lookup();
    } catch (const std::exception&) {
        return {};
    }
}

}  // namespace

std::optional<std::vector<std::string>> look_up_unless_stopped(AddressLookup lookup, const Event* stop) {
    if (!stop) return addresses_from(lookup);
    struct Result {
        Event ended;  // or stop is set
        std::atomic<bool> found{false};
        std::vector<std::string> addresses;
    };
    const auto result = std::make_shared<Result>();
    std::thread([result, lookup = std::move(lookup)] {
        result->addresses = addresses_from(lookup);
        result->found = true;
        result->ended.set();
    }).detach();
    const Event::Watch stopped(stop, [&] { result->ended.set(); });
    result->ended.wait();
    if (stop->is_set() || !result->found) return std::nullopt;
    return std::move(result->addresses);
}

}  // namespace etvr
