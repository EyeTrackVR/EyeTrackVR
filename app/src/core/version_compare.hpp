// Comparing release names such as "EyeTrackApp 0.3.0 BETA 8" (utils/version_utils.py)
#pragma once
#include <optional>
#include <string_view>
#include <vector>

namespace etvr {

struct AppVersion {
    std::vector<int> numbers;
    int stage = 3;  // alpha 0, beta 1, rc 2, release 3
    std::vector<int> stage_number;
};
std::optional<AppVersion> parse_app_version(std::string_view text);
// -1/0/1 when installed is older/equal/newer
std::optional<int> compare_app_versions(std::string_view installed, std::string_view available);

}  // namespace etvr
