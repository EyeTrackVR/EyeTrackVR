// Live values shared between tracking threads and the settings UI (utils/runtime_state.py)
#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace etvr::runtime_state {

void set_value(std::string_view key, double value);
std::optional<double> get_value(std::string_view key);

}  // namespace etvr::runtime_state
