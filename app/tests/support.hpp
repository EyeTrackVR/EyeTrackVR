// What the tests of every module share
#pragma once
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "core/config.hpp"

namespace etvr {

// A file of tests/fixtures, made by the Python app (tests/golden)
Json golden_json(const std::string& name);

// Looks again and again until done holds. False when it did not within the time
bool wait_until(const std::function<bool()>& done, double seconds = 10.0);

}  // namespace etvr
