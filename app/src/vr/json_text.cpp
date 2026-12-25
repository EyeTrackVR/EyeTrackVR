#include "vr/json_text.hpp"

#include <string>

namespace etvr {

using nlohmann::json;

json parse_json_lenient(std::string_view text) {
    json data = json::parse(text, nullptr, false);
    if (!data.is_discarded()) return data;
    const std::string replaced = json(std::string(text)).dump(-1, ' ', false, json::error_handler_t::replace);
    return json::parse(json::parse(replaced).get<std::string>(), nullptr, false);
}

}  // namespace etvr
