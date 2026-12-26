// JSON other programs write (the OpenXR layer's reports, runtime manifests), read as Python's errors="replace" does
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

namespace etvr {

// Bytes that aren't UTF-8 are replaced, so a name in another encoding still leaves the rest readable. is_discarded() when
// it isn't JSON
nlohmann::json parse_json_lenient(std::string_view text);

// Values of another type leave the field alone
void read_field(const nlohmann::json& data, const char* name, std::string& field);
void read_field(const nlohmann::json& data, const char* name, bool& field);
void read_field(const nlohmann::json& data, const char* name, int64_t& field);

}  // namespace etvr
