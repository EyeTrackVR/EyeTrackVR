#include "trackers/core_ml_cache.hpp"

#include <chrono>
#include <functional>
#include <stdexcept>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "core/paths.hpp"

namespace etvr {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr int kCacheDays = 30;
constexpr const char* kReady = "ready";

// This build of the app at this place, on this build of macOS
std::string this_system() {
    const fs::path app = paths::exe_path();
    const std::hash<std::string> hash;
    return fmt::format("{} {} {:x} {:x}", fs::file_size(app), fs::last_write_time(app).time_since_epoch().count(), hash(app.string()),
                       hash(paths::read_file("/System/Library/CoreServices/SystemVersion.plist")));
}

Json to_json(const std::vector<TensorInfo>& infos) {
    Json all = Json::array();
    for (const TensorInfo& info : infos) all.push_back({info.name, info.shape});
    return all;
}

std::vector<TensorInfo> infos_from(const Json& all) {
    std::vector<TensorInfo> infos;
    for (const Json& info : all) infos.push_back({info.at(0), TensorType::Float32, info.at(1)});
    return infos;
}

}  // namespace

CoreMlCache::CoreMlCache(const std::string& model_file, const std::string& runtime) {
    const fs::path home = paths::home_dir();
    if (home.empty()) throw std::runtime_error("no home folder");
    const fs::path all = home / "Library" / "Caches" / "EyeTrackVR" / "Core ML";
    folder_ = all / fmt::format("{:016x}-{}", std::hash<std::string>()(model_file), runtime);
    fs::create_directories(all);
    const auto now = fs::file_time_type::clock::now();
    for (const fs::directory_entry& entry : fs::directory_iterator(all)) {
        if (now - entry.last_write_time() > std::chrono::hours(24 * kCacheDays)) fs::remove_all(entry.path());
    }
    if (!ready()) fs::remove_all(folder_);
    fs::create_directories(folder_);
    fs::last_write_time(folder_, now);
}

bool CoreMlCache::ready() const { return fs::exists(folder_ / kReady); }

void CoreMlCache::set_ready() const { paths::atomic_write(folder_ / kReady, ""); }

void CoreMlCache::remove() const {
    std::error_code error;
    fs::remove_all(folder_, error);
}

void CoreMlCache::prove(const CoreMlProof& proof) const {
    const Json all = {{"system", this_system()},
                      {"inputs", to_json(proof.inputs)},
                      {"outputs", to_json(proof.outputs)},
                      {"model_inputs", to_json(proof.model_inputs)},
                      {"model_outputs", to_json(proof.model_outputs)},
                      {"metadata", proof.metadata},
                      {"answer", proof.answer}};
    paths::atomic_write(folder_ / kReady, all.dump(1));
}

std::optional<CoreMlProof> CoreMlCache::proof() const {
    if (!ready()) return std::nullopt;
    try {
        const Json all = Json::parse(paths::read_file(folder_ / kReady));
        if (all.at("system") != this_system()) return std::nullopt;
        return CoreMlProof{infos_from(all.at("inputs")),        infos_from(all.at("outputs")), infos_from(all.at("model_inputs")),
                           infos_from(all.at("model_outputs")), all.at("metadata"),            all.at("answer")};
    } catch (const Json::exception&) {
        return std::nullopt;  // empty until a proof
    }
}

fs::path CoreMlCache::compiled() const {
    fs::path found;
    for (auto it = fs::recursive_directory_iterator(folder_); it != fs::recursive_directory_iterator(); ++it) {
        if (it->path().extension() != ".mlmodelc") continue;
        if (!found.empty()) throw std::runtime_error("the model went to Core ML in several parts");
        found = it->path();
        it.disable_recursion_pending();
    }
    if (found.empty()) throw std::runtime_error("no compiled model");
    return found;
}

}  // namespace etvr
