#include "osc/vrcft_module_messenger.hpp"

#include <nlohmann/json.hpp>

#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("vrcft_module_messenger");

}  // namespace

void send_module_message(const VrcftModuleMessage& message, OscClient& client) {
    if (message.command.empty() || message.field.empty() || !message.value) {
        logger.error("Misconfiguration in received OSC message for the VRCFT Module");
        return;
    }
    client.send_message("/command/" + message.command + "/" + message.field + "/", {*message.value});
}

void queue_module_settings(OscQueue& queue, const Json& settings) {
    for (const auto& [field, value] : settings.items()) {
        if (field == "gui_VRCFTModuleIPAddress" && value.is_string())
            queue.push_latest(VrcftModuleMessage{"set", field, value.get<std::string>()});
        else if (field == "gui_VRCFTModulePort" && value.is_number_integer())
            queue.push_latest(VrcftModuleMessage{"set", field, value.get<int32_t>()});
        else if ((field == "gui_ShouldEmulateEyeWiden" || field == "gui_ShouldEmulateEyeSquint" || field == "gui_ShouldEmulateEyebrows") &&
                 value.is_boolean())
            queue.push_latest(VrcftModuleMessage{"set", field, value.get<bool>()});
    }
}

}  // namespace etvr
