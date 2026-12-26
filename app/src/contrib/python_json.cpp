#include "contrib/python_json.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cmath>

namespace etvr::contrib {
namespace {

using Json = nlohmann::json;

std::string float_text(double value) {
    if (std::isnan(value)) return "NaN";
    if (std::isinf(value)) return value < 0 ? "-Infinity" : "Infinity";
    std::string text = fmt::format("{}", value);  // the shortest digits, in Python's choice of notation
    if (text.find_first_of(".e") == std::string::npos) text += ".0";
    return text;
}

void write(const Json& value, bool ensure_ascii, std::string& out) {
    const auto text = [&](const Json& string) { return string.dump(-1, ' ', ensure_ascii); };
    const char* separator = "";
    if (value.is_object()) {
        out += '{';
        for (const auto& [key, item] : value.items()) {
            out += separator;
            out += text(key) + ": ";
            write(item, ensure_ascii, out);
            separator = ", ";
        }
        out += '}';
    } else if (value.is_array()) {
        out += '[';
        for (const Json& item : value) {
            out += separator;
            write(item, ensure_ascii, out);
            separator = ", ";
        }
        out += ']';
    } else {
        out += value.is_number_float() ? float_text(value.get<double>()) : text(value);
    }
}

}  // namespace

std::string python_dumps(const Json& value, bool ensure_ascii) {
    std::string out;
    write(value, ensure_ascii, out);
    return out;
}

}  // namespace etvr::contrib
