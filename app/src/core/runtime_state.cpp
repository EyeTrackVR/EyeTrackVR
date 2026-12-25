#include "core/runtime_state.hpp"

#include <functional>
#include <map>
#include <mutex>

namespace etvr::runtime_state {
namespace {
std::mutex mutex;
std::map<std::string, double, std::less<>> values;
}  // namespace

void set_value(std::string_view key, double value) {
    std::lock_guard lock(mutex);
    if (const auto it = values.find(key); it != values.end()) it->second = value;
    else values.emplace(key, value);
}

std::optional<double> get_value(std::string_view key) {
    std::lock_guard lock(mutex);
    const auto it = values.find(key);
    return it == values.end() ? std::nullopt : std::optional(it->second);
}

}  // namespace etvr::runtime_state
