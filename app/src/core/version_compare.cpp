#include "core/version_compare.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <string>
#include <tuple>

namespace etvr {
namespace {

std::vector<int> numbers_in(const std::string& text) {
    std::vector<int> out;
    for (size_t at = 0; at < text.size();) {
        const size_t dot = std::min(text.find('.', at), text.size());
        out.push_back(static_cast<int>(std::strtol(text.substr(at, std::min<size_t>(dot - at, 9)).c_str(), nullptr, 10)));
        at = dot + 1;
    }
    return out;
}

}  // namespace

std::optional<AppVersion> parse_app_version(std::string_view text) {
    static const std::regex pattern(
        R"((?:eyetrackapp\s+)?v?(\d+(?:\.\d+)+)(?:[\s._-]*(alpha|beta|rc)[\s._-]*(\d+(?:\.\d+)*)?)?)", std::regex::icase);
    const std::string value(text);
    std::smatch match;
    if (!std::regex_search(value, match, pattern)) return std::nullopt;
    AppVersion version;
    version.numbers = numbers_in(match[1]);
    if (match[2].matched) {
        const char stage = static_cast<char>(std::tolower(static_cast<unsigned char>(*match[2].first)));
        version.stage = stage == 'a' ? 0 : stage == 'b' ? 1 : 2;
    }
    version.stage_number = match[3].matched ? numbers_in(match[3]) : std::vector<int>{0};
    return version;
}

std::optional<int> compare_app_versions(std::string_view installed, std::string_view available) {
    auto a = parse_app_version(installed), b = parse_app_version(available);
    if (!a || !b) return std::nullopt;
    // "RC 1" == "RC 1.0"
    const size_t width = std::max(a->numbers.size(), b->numbers.size());
    const size_t stage_width = std::max(a->stage_number.size(), b->stage_number.size());
    for (AppVersion* v : {&*a, &*b}) {
        v->numbers.resize(width);
        v->stage_number.resize(stage_width);
    }
    const auto left = std::tie(a->numbers, a->stage, a->stage_number), right = std::tie(b->numbers, b->stage, b->stage_number);
    return left < right ? -1 : right < left ? 1 : 0;
}

}  // namespace etvr
