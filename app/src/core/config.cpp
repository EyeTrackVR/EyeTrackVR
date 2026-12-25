#include "core/config.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <system_error>

#include "core/field_names.inc"
#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("config");

// ---- Reading one value, as leniently as the settings file always was ("5" and 5.0 are 5, 1 is true)

std::optional<double> number_from(const Json& j) {
    if (j.is_boolean()) return j.get<bool>() ? 1.0 : 0.0;
    if (j.is_number()) return j.get<double>();
    if (!j.is_string()) return std::nullopt;
    const std::string text = j.get<std::string>();
    const char* begin = text.c_str();
    char* end = nullptr;
    const double value = std::strtod(begin, &end);
    while (end && *end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (end == begin || *end) return std::nullopt;
    return value;
}

bool read(const Json& j, bool& out) {
    if (j.is_boolean()) return out = j.get<bool>(), true;
    if (j.is_number()) {
        const double v = j.get<double>();
        if (v != 0.0 && v != 1.0) return false;
        return out = v == 1.0, true;
    }
    if (!j.is_string()) return false;
    std::string text = j.get<std::string>();
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* yes : {"1", "true", "t", "yes", "y", "on"})
        if (text == yes) return out = true, true;
    for (const char* no : {"0", "false", "f", "no", "n", "off"})
        if (text == no) return out = false, true;
    return false;
}
bool read(const Json& j, int& out) {
    const auto v = number_from(j);
    if (!v || !std::isfinite(*v) || *v != std::floor(*v) || std::abs(*v) > 2147483647.0) return false;
    return out = static_cast<int>(*v), true;
}
bool read(const Json& j, double& out) {
    const auto v = number_from(j);
    return v ? (out = *v, true) : false;
}
bool read(const Json& j, std::string& out) { return j.is_string() ? (out = j.get<std::string>(), true) : false; }
bool read(const Json& j, Json& out) { return j.is_object() ? (out = j, true) : false; }
bool read(const Json& j, EyeId& out) {
    int v = 0;
    if (!read(j, v) || v < 0 || v > static_cast<int>(EyeId::Bsb2e)) return false;
    return out = static_cast<EyeId>(v), true;
}
bool read(const Json& j, CaptureSource& out) {
    if (j.is_null()) return out = std::monostate{}, true;
    if (j.is_string()) return out = j.get<std::string>(), true;
    int v = 0;
    if (j.is_boolean() || !read(j, v)) return false;
    return out = v, true;
}
bool read(const Json& j, std::array<double, 4>& out) {
    if (!j.is_array() || j.size() != 4) return false;
    std::array<double, 4> values{};
    for (size_t i = 0; i < 4; ++i) {
        if (!j[i].is_number() || !std::isfinite(j[i].get<double>())) return false;
        values[i] = j[i].get<double>();
    }
    return out = values, true;
}
template <class T>
bool read(const Json& j, std::optional<T>& out);
template <class T>
bool read(const Json& j, std::vector<T>& out) {
    if (!j.is_array()) return false;
    std::vector<T> values;
    values.reserve(j.size());
    for (const auto& item : j) {
        T value{};
        if (!read(item, value)) return false;
        values.push_back(std::move(value));
    }
    return out = std::move(values), true;
}
template <class T>
bool read(const Json& j, std::optional<T>& out) {
    if (j.is_null()) return out.reset(), true;
    T value{};
    return read(j, value) ? (out = std::move(value), true) : false;
}

// ---- Writing

Json write(const CaptureSource& s) {
    if (const int* index = std::get_if<int>(&s)) return *index;
    if (const auto* text = std::get_if<std::string>(&s)) return *text;
    return nullptr;
}
template <class T>
Json write(const T& v);
template <class T>
Json write(const std::optional<T>& v) {
    return v ? write(*v) : Json(nullptr);
}
template <class T>
Json write(const std::vector<T>& v) {
    Json out = Json::array();
    for (const auto& item : v) out.push_back(write(item));
    return out;
}
template <class T>
Json write(const T& v) {
    return Json(v);
}

// Every saved field by name
template <class S, class F>
void each_camera_field(S& c, F&& f) {
#define X(name) f(#name, c.name);
    ETVR_CAMERA_FIELDS(X)
#undef X
}
template <class S, class F>
void each_settings_field(S& s, F&& f) {
#define X(name) f(#name, s.name);
    ETVR_SETTINGS_FIELDS(X)
#undef X
}

Json camera_to_json(const CameraConfig& camera) {
    Json out = Json::object();
    each_camera_field(camera, [&](const char* name, const auto& value) { out[name] = write(value); });
    return out;
}

// Older files store 0 for "no calibration"
bool is_missing_calibration(std::string_view name, const Json& value) {
    return (name == "calib_axes" || name == "calib_evecs" || name == "calib_center") && value.is_number_integer() && value == 0;
}

template <class S, class Each>
void read_fields(const Json& data, S& target, Each each, const std::string& prefix, std::vector<std::string>* dropped) {
    each(target, [&](const char* name, auto& value) {
        const auto it = data.find(name);
        if (it == data.end()) return;
        const Json& stored = is_missing_calibration(name, *it) ? Json(nullptr) : *it;
        if (read(stored, value)) return;
        logger.warning("Settings field {}{} is invalid, using its default", prefix, name);
        if (dropped) dropped->push_back(prefix + name);
    });
}

struct EachCamera {
    template <class S, class F> void operator()(S& s, F&& f) const { each_camera_field(s, f); }
};
struct EachSettings {
    template <class S, class F> void operator()(S& s, F&& f) const { each_settings_field(s, f); }
};

// Python wrote NaN and Infinity as bare words, which JSON does not have
std::string without_bare_nan(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool quoted = false;
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (quoted) {
            out += c;
            if (c == '\\' && i + 1 < text.size()) out += text[++i];
            else if (c == '"') quoted = false;
            ++i;
            continue;
        }
        bool replaced = false;
        for (std::string_view word : {"NaN", "-Infinity", "Infinity"}) {
            if (text.compare(i, word.size(), word) == 0) {
                out += "null";
                i += word.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        quoted = c == '"';
        out += c;
        ++i;
    }
    return out;
}

Json parse_file(const paths::fs::path& path) {
    const std::string text = paths::read_file(path);
    Json data = Json::parse(text, nullptr, false);
    if (data.is_discarded()) data = Json::parse(without_bare_nan(text));
    if (!data.is_object()) throw std::runtime_error("the root is not an object");
    return data;
}

bool truthy(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return false;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0;
    return !it->empty();
}
bool present(const Json& object, const char* key) { return object.contains(key) && !object[key].is_null(); }

}  // namespace

// ---- Capture sources

bool has_source(const CaptureSource& source) {
    if (const auto* text = std::get_if<std::string>(&source)) return !text->empty();
    return std::holds_alternative<int>(source);
}

std::string source_text(const CaptureSource& source) {
    if (const int* index = std::get_if<int>(&source)) return std::to_string(*index);
    if (const auto* text = std::get_if<std::string>(&source)) return *text;
    return {};
}

std::string http_source_url(std::string_view address) {
    std::string url = "http://" + std::string(address);
    if (address.find('/') == std::string_view::npos) url += '/';
    return url;
}

CaptureSource parse_source(std::string_view typed) {
    const auto first = typed.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const std::string address(typed.substr(first, typed.find_last_not_of(" \t\r\n") - first + 1));
    if (address.size() < 10 && std::all_of(address.begin(), address.end(), [](unsigned char c) { return std::isdigit(c); }))
        return std::stoi(address);
    const auto starts = [&](std::string_view p) { return address.rfind(p, 0) == 0; };
    if (starts("COM") || starts("/dev") || starts("uvc:") || address.find("://") != std::string::npos) return address;
    if (address.size() >= 4 && address.compare(address.size() - 4, 4, ".mp4") == 0) return address;
    if (address.size() > 5) return http_source_url(address);
    return address;
}

// ---- JSON

Json settings_to_json(const Settings& settings) {
    Json out = Json::object();
    each_settings_field(settings, [&](const char* name, const auto& value) { out[name] = write(value); });
    return out;
}

Json to_json(const Config& config) {
    return Json{{"version", config.version},
                {"right_eye", camera_to_json(config.right_eye)},
                {"left_eye", camera_to_json(config.left_eye)},
                {"bsb2e", camera_to_json(config.bsb2e)},
                {"settings", settings_to_json(config.settings)},
                {"eye_display_id", static_cast<int>(config.eye_display_id)}};
}

Config config_from_json(Json data, std::vector<std::string>* dropped) {
    Config config;
    const auto drop = [&](const char* name) {
        logger.warning("Settings field {} is invalid, using its default", name);
        if (dropped) dropped->push_back(name);
    };
    const auto section = [&](const char* name) -> const Json* {
        const auto it = data.find(name);
        if (it == data.end()) return nullptr;
        if (it->is_object()) return &*it;
        drop(name);
        return nullptr;
    };
    if (data.contains("version") && !read(data["version"], config.version)) drop("version");
    if (data.contains("eye_display_id") && !read(data["eye_display_id"], config.eye_display_id)) drop("eye_display_id");
    if (const Json* j = section("right_eye")) read_fields(*j, config.right_eye, EachCamera{}, "right_eye.", dropped);
    if (const Json* j = section("left_eye")) read_fields(*j, config.left_eye, EachCamera{}, "left_eye.", dropped);
    if (const Json* j = section("bsb2e")) read_fields(*j, config.bsb2e, EachCamera{}, "bsb2e.", dropped);
    if (const Json* j = section("settings")) {
        Settings& s = config.settings;
        read_fields(*j, s, EachSettings{}, "settings.", dropped);
        // Older files have one lid threshold for both eyes
        const auto inherit = [&](const char* common, const char* side, double from, double& to) {
            if (j->contains(common) && !j->contains(side)) to = from;
        };
        inherit("leap_lid_close_threshold", "leap_lid_close_threshold_left", s.leap_lid_close_threshold, s.leap_lid_close_threshold_left);
        inherit("leap_lid_close_threshold", "leap_lid_close_threshold_right", s.leap_lid_close_threshold, s.leap_lid_close_threshold_right);
        inherit("leap_lid_widen_threshold", "leap_lid_widen_threshold_left", s.leap_lid_widen_threshold, s.leap_lid_widen_threshold_left);
        inherit("leap_lid_widen_threshold", "leap_lid_widen_threshold_right", s.leap_lid_widen_threshold, s.leap_lid_widen_threshold_right);
    }
    return config;
}

Json migrate_config(Json data) {
    if (!data.is_object()) return data;
    int stored = 1;
    if (data.contains("version") && !read(data["version"], stored)) stored = 1;
    const auto each_eye = [&](auto&& change) {
        for (const char* key : {"left_eye", "right_eye", "bsb2e"})
            if (data.contains(key) && data[key].is_object()) change(data[key]);
    };
    Json none = Json::object();
    Json& settings = data.contains("settings") && data["settings"].is_object() ? data["settings"] : none;

    if (stored < 2) {
        each_eye([](Json& eye) {
            eye["leap_calibrated"] = false;
            eye["leap_calibration_percentile_90"] = 0;
            eye["leap_calibration_percentile_2"] = 0;
            eye["leap_lid_metric_version"] = 0;
        });
        logger.info("Migrated config from v1: reset leap lid calibration");
    }
    if (stored < 3) {
        const bool legacy = truthy(settings, "gui_NEXT_calibration");
        each_eye([&](Json& eye) {
            eye["next_classic_calibration_active"] =
                legacy && present(eye, "calib_axes") && present(eye, "calib_evecs") && present(eye, "calib_XOFF");
        });
        logger.info("Migrated config from v2: recorded NEXT calibration ownership");
    }
    if (stored < 4 && truthy(settings, "gui_NEXT_BSB")) {
        settings["gui_NEXT_BSB"] = false;
        settings["gui_NEXT"] = true;
        logger.info("Migrated config from v3: NEXT BSB folded into NEXT");
    }
    if (stored < 5) settings.erase("gui_NEXT_calibration");
    if (stored < 6 && data.contains("settings")) {
        // "TOBII LARGE" became headset PSVR + size LARGE
        std::string variant = truthy(settings, "gui_model_variant") && settings["gui_model_variant"].is_string()
                                  ? settings["gui_model_variant"].get<std::string>()
                                  : "ETVR";
        std::transform(variant.begin(), variant.end(), variant.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        std::vector<std::string> parts;
        for (size_t at = 0; (at = variant.find_first_not_of(" \t", at)) != std::string::npos;) {
            const size_t end = std::min(variant.find_first_of(" \t", at), variant.size());
            parts.push_back(variant.substr(at, end - at));
            at = end;
        }
        if (!parts.empty() && parts[0] == "TOBII") {
            parts[0] = "PSVR";
            settings["gui_model_variant"] = "PSVR";
        }
        if (parts.size() > 1) {
            settings["gui_model_variant"] = parts[0];
            settings["gui_model_size"] = parts[1];
        }
    }
    if (stored < 7 && settings.contains("gui_osc_oscquery") && settings["gui_osc_oscquery"] == Json(false)) {
        settings["gui_osc_oscquery"] = true;
        logger.info("Migrated config from v6: receive on an automatic port (OSCQuery)");
    }
    if (stored < 8) {
        const auto any = [&](std::initializer_list<const char*> names) {
            return std::any_of(names.begin(), names.end(), [&](const char* n) { return truthy(settings, n); });
        };
        if (any({"gui_HSF", "gui_HSRAC", "gui_AHSF"}) && !any({"gui_NEXT", "gui_LEAP", "gui_DADDY", "gui_AHRAC", "gui_RANSAC3D"})) {
            settings["gui_AHRAC"] = true;
            logger.info("Migrated config from v7: removed tracker replaced by AHRAC");
        }
    }
    if (stored < 9) {
        for (const char* name : {"gui_NEXT_lid_sync", "gui_NEXT_brow_sync"})
            if (settings.contains(name) && settings[name] == Json(50)) settings[name] = kDefaultSync;
    }
    data["version"] = kConfigVersion;
    return data;
}

// ---- The store

ConfigStore::ConfigStore(paths::fs::path directory) : directory_(std::move(directory)), current_(std::make_shared<Config>()) {}

ConfigPtr ConfigStore::get() const {
    std::lock_guard lock(mutex_);
    return current_;
}

void ConfigStore::keep_corrupt_copy() const {
    auto copy = file();
    copy.replace_extension(".corrupt");
    try {
        paths::atomic_write(copy, paths::read_file(file()));
        logger.warning("Kept a copy of the unreadable settings as {}", paths::to_utf8(copy));
    } catch (const std::exception& e) {
        logger.warning("Could not keep a copy of the unreadable settings: {}", e.what());
    }
}

void ConfigStore::load() {
    const auto publish = [this](Config config) {
        std::lock_guard lock(mutex_);
        current_ = std::make_shared<const Config>(std::move(config));
    };
    std::error_code ec;
    if (!paths::fs::exists(file(), ec)) {
        logger.info("No settings file, using base settings");
        return publish({});
    }
    try {
        std::vector<std::string> dropped;
        Config config = config_from_json(migrate_config(parse_file(file())), &dropped);
        if (!dropped.empty()) keep_corrupt_copy();
        return publish(std::move(config));
    } catch (const std::exception& e) {
        logger.warning("Failed to load settings file: {}", e.what());
    }
    // The app saves straight after loading: keep what the user had first
    keep_corrupt_copy();
    if (paths::fs::exists(backup_file(), ec)) {
        try {
            publish(config_from_json(migrate_config(parse_file(backup_file()))));
            logger.info("Using backup settings");
            return;
        } catch (const std::exception& e) {
            logger.warning("Failed to load backup settings file: {}", e.what());
        }
    }
    logger.info("Using base settings");
    publish({});
}

void ConfigStore::edit(const std::function<void(Config&)>& change, bool save_now) {
    {
        std::lock_guard writing(write_mutex_);
        auto next = std::make_shared<Config>(*get());
        change(*next);
        std::lock_guard lock(mutex_);
        current_ = std::move(next);
    }
    if (save_now) save();
}

void ConfigStore::update(const Json& settings, bool save_now) {
    Json applied = Json::object();
    edit([&](Config& config) {
        std::vector<std::string> dropped;
        read_fields(settings, config.settings, EachSettings{}, "settings.", &dropped);
        const Json now = settings_to_json(config.settings);
        for (const auto& [name, value] : settings.items()) {
            if (now.contains(name)) applied[name] = now[name];
            else logger.warning("Settings field {} does not exist", name);
        }
    });
    notify(applied, std::nullopt);
    if (save_now) save();
}

bool ConfigStore::update_eye(EyeId eye, const Json& fields, bool save_now, bool notify_listeners) {
    if (eye != EyeId::Left && eye != EyeId::Right) return false;
    CaptureSource source;
    const bool has_new_source = fields.contains("capture_source");
    if (has_new_source) {
        read(fields["capture_source"], source);
        if (const auto* text = std::get_if<std::string>(&source)) source = parse_source(*text);
        const auto config = get();
        if (config->eye(eye == EyeId::Left ? EyeId::Right : EyeId::Left).capture_source == source) {
            logger.warning("Capture source {} already in use by the other camera.", source_text(source));
            return false;
        }
    }
    bool changed = false;
    edit([&](Config& config) {
        CameraConfig& camera = config.eye(eye);
        const Json before = camera_to_json(camera);
        Json rest = fields;
        rest.erase("capture_source");
        read_fields(rest, camera, EachCamera{}, "", nullptr);
        if (has_new_source) camera.capture_source = source;
        changed = camera_to_json(camera) != before;
    });
    if (save_now) save();
    if (notify_listeners) notify(fields, eye);
    return changed;
}

void ConfigStore::disable_saving() {
    std::lock_guard lock(save_mutex_);
    saving_disabled_ = true;
}

void ConfigStore::save(bool write_backup) {
    std::lock_guard lock(save_mutex_);
    if (saving_disabled_) return;
    const std::string data = to_json(*get()).dump(-1, ' ', false, Json::error_handler_t::replace);
    std::optional<std::string> previous;
    std::error_code ec;
    try {
        if (paths::fs::exists(file(), ec)) previous = paths::read_file(file());
    } catch (const std::exception&) {
    }
    const bool unchanged = previous == data;
    if (write_backup && unchanged && paths::fs::exists(backup_file(), ec)) return;
    try {
        // A corrupt main file must never overwrite a good backup; clearing the settings must not keep the old ones
        if (!write_backup) paths::atomic_write(backup_file(), data);
        else if (previous && Json::parse(without_bare_nan(*previous), nullptr, false).is_object()) paths::atomic_write(backup_file(), *previous);
    } catch (const std::exception& e) {
        logger.debug("Could not write the settings backup: {}", e.what());
    }
    if (unchanged) return;
    try {
        paths::atomic_write(file(), data);
    } catch (const std::exception& e) {
        logger.error("Could not save the settings: {}", e.what());
        throw;
    }
    logger.info("Config saved successfully");
}

void ConfigStore::add_listener(Listener listener, std::optional<EyeId> eye) {
    std::lock_guard lock(mutex_);
    listeners_.emplace_back(std::move(listener), eye);
}

void ConfigStore::notify(const Json& changes, std::optional<EyeId> eye) {
    decltype(listeners_) listeners;
    {
        std::lock_guard lock(mutex_);
        listeners = listeners_;
    }
    for (const auto& [listener, wanted] : listeners)
        if (!eye || !wanted || *eye == *wanted) listener(changes);
}

}  // namespace etvr
