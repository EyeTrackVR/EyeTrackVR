#include "vr/json_text.hpp"

#include <nlohmann/json.hpp>

namespace etvr {

using nlohmann::json;

json parse_json_lenient(std::string_view text) {
    json data = json::parse(text, nullptr, false);
    if (!data.is_discarded()) return data;
    const std::string replaced = json(std::string(text)).dump(-1, ' ', false, json::error_handler_t::replace);
    return json::parse(json::parse(replaced).get<std::string>(), nullptr, false);
}

void read_field(const json& data, const char* name, std::string& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_string()) field = found->get<std::string>();
}
void read_field(const json& data, const char* name, bool& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_boolean()) field = found->get<bool>();
}
void read_field(const json& data, const char* name, int64_t& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_number_integer()) field = found->get<int64_t>();
}

}  // namespace etvr
