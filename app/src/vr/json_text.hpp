// JSON other programs write (the OpenXR layer's reports, runtime manifests), read as Python's errors="replace" does
#pragma once
#include <string_view>

#include <nlohmann/json.hpp>

namespace etvr {

// Bytes that aren't UTF-8 are replaced, so a name in another encoding still leaves the rest readable. is_discarded() when
// it isn't JSON
nlohmann::json parse_json_lenient(std::string_view text);

}  // namespace etvr
