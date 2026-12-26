#include "osc/avatar.hpp"

#include <algorithm>
#include <charconv>
#include <exception>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "platform/os.hpp"

namespace etvr::vrcft {
namespace {

// Deeper than any avatar's folders
constexpr int kMaxTreeDepth = 100;

// Ids come from the network and end up in a path
bool is_safe_avatar_id(const std::string& id) {
    return !id.empty() && id.find("..") == std::string::npos && id.find_first_of(std::string_view("/\\*?[]\0", 8)) == std::string::npos;
}

// The UTF-16 unit of an escape like "\u00e9" that text starts with, else 0
unsigned escaped_unit(std::string_view text) {
    unsigned unit = 0;
    if (text.size() < 6 || !text.starts_with("\\u")) return 0;
    const auto [end, error] = std::from_chars(text.data() + 2, text.data() + 6, unit, 16);
    return error == std::errc() && end == text.data() + 6 ? unit : 0;
}

// JSON as Python's parser takes it, for ours: NaN and Infinity become null, and half a surrogate pair a zero character,
// which has_text() refuses in an address
std::string strict_json(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool in_string = false;
    while (!text.empty()) {
        size_t size = 1;
        std::string_view instead;
        if (in_string && text[0] == '\\') {
            size = 2;
            if (const unsigned unit = escaped_unit(text); unit >= 0xD800 && unit <= 0xDFFF) {
                const unsigned next = unit < 0xDC00 ? escaped_unit(text.substr(6)) : 0;
                const bool pair = next >= 0xDC00 && next <= 0xDFFF;
                size = pair ? 12 : 6;
                if (!pair) instead = "\\u0000";
            }
        } else if (text[0] == '"') {
            in_string = !in_string;
        } else if (!in_string) {
            for (const std::string_view word : {"NaN", "Infinity", "-Infinity"}) {
                if (!text.starts_with(word)) continue;
                size = word.size();
                instead = "null";
            }
        }
        out += instead.empty() ? text.substr(0, size) : instead;
        text.remove_prefix(std::min(size, text.size()));
    }
    return out;
}

// Throws nlohmann::json::exception
template <class J>
J parse_json(const std::string& text) {
    J parsed = J::parse(text, nullptr, false);
    if (parsed.is_discarded()) parsed = J::parse(strict_json(text));
    return parsed;
}

bool has_text(const std::string& address) { return !address.empty() && address.find('\0') == std::string::npos; }

std::string_view last_part(std::string_view address) { return address.substr(address.rfind('/') + 1); }

template <class J>
const J* member(const J& node, const char* key) {
    if (!node.is_object()) return nullptr;
    const auto found = node.find(key);
    return found == node.end() ? nullptr : &*found;
}
template <class J>
std::string text_member(const J& node, const char* key) {
    const J* value = member(node, key);
    return value && value->is_string() ? value->template get<std::string>() : "";
}

std::optional<ParamType> json_type(const std::string& name) {
    if (name == "Float") return ParamType::Float;
    if (name == "Int") return ParamType::Int;
    if (name == "Bool") return ParamType::Bool;
    if (name == "String") return ParamType::String;
    return std::nullopt;
}

std::optional<ParamType> osc_type(const std::string& tags) {
    switch (tags.empty() ? '\0' : tags[0]) {
        case 'f':
        case 'd': return ParamType::Float;
        case 'i':
        case 'h': return ParamType::Int;
        case 'T':
        case 'F': return ParamType::Bool;
        case 's': return ParamType::String;
        default: return std::nullopt;
    }
}

std::optional<AvatarInfo> read_config(const paths::fs::path& file, const std::string& avatar_id) {
    Json config;
    try {
        config = parse_json<Json>(paths::read_file(file));  // skips the byte order mark VRChat writes
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (text_member(config, "id") != avatar_id) return std::nullopt;
    AvatarInfo info;
    info.id = avatar_id;
    info.name = text_member(config, "name");
    const Json* entries = member(config, "parameters");
    if (!entries || !entries->is_array()) return info;
    for (const Json& entry : *entries) {
        const Json* input = member(entry, "input");
        const std::optional<ParamType> type = input ? json_type(text_member(*input, "type")) : std::nullopt;
        if (!type) continue;
        std::string address = text_member(*input, "address");
        if (!has_text(address)) continue;
        std::string name(last_part(address));
        info.parameters.push_back({std::move(name), std::move(address), *type});
    }
    return info;
}

using Tree = nlohmann::ordered_json;

const Tree* child(const Tree* node, const char* key) { return node ? member(*node, key) : nullptr; }

// The first of the values of /avatar/<name>
const Tree* first_value(const Tree& tree, const char* name) {
    const Tree* values = child(child(child(&tree, "CONTENTS"), name), "VALUE");
    return values && values->is_array() && !values->empty() ? &(*values)[0] : nullptr;
}

std::string avatar_id(const Tree& tree) {
    const Tree* id = first_value(tree, "change");
    return id && id->is_string() ? id->get<std::string>() : "";
}

void collect_parameters(const Tree& node, std::vector<AvatarParameter>& out, int depth) {
    if (depth > kMaxTreeDepth) return;
    if (const Tree* contents = member(node, "CONTENTS"); contents && contents->is_object() && !contents->empty()) {
        for (const Tree& entry : *contents) collect_parameters(entry, out, depth + 1);
        return;
    }
    std::string address = text_member(node, "FULL_PATH");
    const std::optional<ParamType> type = osc_type(text_member(node, "TYPE"));
    if (!has_text(address) || !type) return;
    std::string name(last_part(address));
    out.push_back({std::move(name), std::move(address), *type});
}

std::optional<Tree> fetch_tree(const std::string& host, int port, double timeout_s, const Event* stop, http::Client& client) {
    http::Request request;
    request.url = "http://" + host + ":" + std::to_string(port) + "/avatar";
    request.connect_timeout_s = request.read_timeout_s = timeout_s;
    request.follow_redirects = request.use_proxy = false;
    request.cancel = stop;
    try {
        const http::Response response = client.send(request);
        if (!response.ok()) return std::nullopt;
        return parse_json<Tree>(response.body);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace

std::vector<paths::fs::path> vrchat_osc_directories(const paths::fs::path& home) {
    const paths::fs::path osc = paths::fs::path("AppData") / "LocalLow" / "VRChat" / "VRChat" / "OSC";
    std::vector<paths::fs::path> found;
    const auto add = [&found](const paths::fs::path& directory) {
        if (std::error_code error; paths::fs::is_directory(directory, error)) found.push_back(directory);
    };
    if (os::kIsWindows) {
        add(home / osc);
    } else {  // VRChat's Proton prefix in Steam's default library
        const paths::fs::path user = paths::fs::path("steamapps/compatdata/438100/pfx/drive_c/users/steamuser") / osc;
        add(home / ".steam" / "steam" / user);
        add(home / ".local" / "share" / "Steam" / user);
    }
    return found;
}

std::optional<AvatarInfo> load_avatar_config(const std::string& avatar_id, const std::vector<paths::fs::path>& directories) {
    if (!is_safe_avatar_id(avatar_id)) return std::nullopt;
    for (const paths::fs::path& directory : directories) {
        std::error_code error;
        const paths::fs::directory_iterator end;
        for (paths::fs::directory_iterator user(directory, error); !error && user != end; user.increment(error)) {
            if (!paths::to_utf8(user->path().filename()).starts_with("usr_")) continue;
            // Added as text: an id like "c:x" must not count as a drive
            paths::fs::path file = user->path() / "Avatars" / "";
            file += paths::from_utf8(avatar_id + ".json");
            if (auto info = read_config(file, avatar_id)) return info;
        }
    }
    return std::nullopt;
}

AvatarInfo avatar_from_tree(const nlohmann::ordered_json& tree) {
    AvatarInfo info;
    info.id = avatar_id(tree);
    if (const Tree* accepted = first_value(tree, "avatarfullfacetracking"); accepted && accepted->is_boolean()) {
        info.full_face_tracking = accepted->get<bool>();
    }
    if (const Tree* parameters = child(child(&tree, "CONTENTS"), "parameters")) collect_parameters(*parameters, info.parameters, 0);
    return info;
}

std::optional<AvatarInfo> fetch_avatar_oscquery(const std::string& host, int port, double timeout_s, const Event* stop,
                                                http::Client& client) {
    const std::optional<Tree> tree = fetch_tree(host, port, timeout_s, stop, client);
    if (!tree) return std::nullopt;
    AvatarInfo info = avatar_from_tree(*tree);
    if (const auto config = load_avatar_config(info.id)) info.name = config->name;
    return info;
}

std::optional<std::string> fetch_avatar_id_oscquery(const std::string& host, int port, double timeout_s, const Event* stop,
                                                    http::Client& client) {
    const std::optional<Tree> tree = fetch_tree(host, port, timeout_s, stop, client);
    return tree ? std::optional<std::string>(avatar_id(*tree)) : std::nullopt;
}

}  // namespace etvr::vrcft
