// Name lookups that do not hold up a stop: the system's own can take many seconds
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/sync.hpp"

namespace etvr {

using AddressLookup = std::function<std::vector<std::string>()>;

// What lookup returns, {} when it throws, or nullopt once stop is set (null: just calls it). A lookup that is left behind
// goes on alone, so it must own everything it uses
std::optional<std::vector<std::string>> look_up_unless_stopped(AddressLookup lookup, const Event* stop);

}  // namespace etvr
