// The parameters of the avatar worn in VRChat, from its OSCQuery server or its config files (pyvrcft/avatar.py)
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/config.hpp"
#include "core/paths.hpp"
#include "core/sync.hpp"
#include "platform/http.hpp"

namespace etvr::vrcft {

enum class ParamType { Float, Int, Bool, String };

struct AvatarParameter {
    std::string name;     // the last part of the address, "JawOpen4"
    std::string address;  // "/avatar/parameters/FT/v2/JawOpen4"
    ParamType type = ParamType::Float;
    bool operator==(const AvatarParameter&) const = default;
};

struct AvatarInfo {
    std::string id;
    std::string name;
    std::vector<AvatarParameter> parameters;
    // The avatar accepts VRChat's native /tracking/face/v1. nullopt when not known
    std::optional<bool> full_face_tracking;
};

// VRChat's OSC folders under home that exist
std::vector<paths::fs::path> vrchat_osc_directories(const paths::fs::path& home = paths::home_dir());
// Reads <directory>/usr_*/Avatars/<id>.json. nullopt for an unsafe id or when no valid file is found
std::optional<AvatarInfo> load_avatar_config(const std::string& avatar_id,
                                             const std::vector<paths::fs::path>& directories = vrchat_osc_directories());

// The answer to GET /avatar, without the avatar's name. Anything unexpected in it is left out.
// Ordered: of two parameters for the same bit the first one is used
AvatarInfo avatar_from_tree(const nlohmann::ordered_json& tree);

// Both block for up to timeout_s, or until stop is set (may be null), without a proxy or redirects.
// nullopt when VRChat did not answer with valid JSON
std::optional<AvatarInfo> fetch_avatar_oscquery(const std::string& host, int port, double timeout_s = 3.0,
                                                const Event* stop = nullptr, http::Client& client = http::default_client());
// Only the avatar's id, "" when the answer has none
std::optional<std::string> fetch_avatar_id_oscquery(const std::string& host, int port, double timeout_s = 1.0,
                                                    const Event* stop = nullptr, http::Client& client = http::default_client());

}  // namespace etvr::vrcft
