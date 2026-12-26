#include "osc/vrcft_module_messenger.hpp"

#include <nlohmann/json.hpp>

#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("vrcft_module_messenger");

std::optional<OscArg> to_arg(const std::string& field, const Json& value) {
    static const Json kDefaults = settings_to_json(Settings{});
    if (value.is_boolean()) return OscArg(value.get<bool>());
    if (value.is_string()) return OscArg(value.get<std::string>());
    if (!value.is_number()) return std::nullopt;
    // The module reads by type: 1 for a setting that holds fractions must go out as 1.0
    const auto known = kDefaults.find(field);
    if (value.is_number_float() || (known != kDefaults.end() && known->is_number_float())) return OscArg(value.get<double>());
    return OscArg(value.get<int32_t>());
}

}  // namespace

void send_module_message(const VrcftModuleMessage& message, OscClient& client) {
    if (message.command.empty() || message.field.empty() || !message.value) {
        logger.error("Misconfiguration in received OSC message for the VRCFT Module");
        return;
    }
    client.send_message("/command/" + message.command + "/" + message.field + "/", {*message.value});
}

void queue_module_settings(OscQueue& queue, const Json& settings) {
    for (const auto& [field, value] : settings.items()) queue.push_latest(VrcftModuleMessage{"set", field, to_arg(field, value)});
}

}  // namespace etvr
