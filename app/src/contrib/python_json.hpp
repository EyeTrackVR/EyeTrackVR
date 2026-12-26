// JSON written as Python's json.dumps(sort_keys=True) writes it
#pragma once
#include <string>

#include <nlohmann/json_fwd.hpp>

namespace etvr::contrib {

// ensure_ascii: other characters as \uXXXX. All text in value must be well-formed UTF-8
std::string python_dumps(const nlohmann::json& value, bool ensure_ascii = true);

}  // namespace etvr::contrib
