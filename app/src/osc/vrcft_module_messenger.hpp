// Settings for the ETVR module inside VRCFaceTracking (osc/vrcft_module_messenger.py, settings/vrcft_module_settings.py)
#pragma once
#include "core/config.hpp"
#include "osc/osc_client.hpp"
#include "osc/osc_message.hpp"

namespace etvr {

// Sends /command/<command>/<field>/ with the value. Logs an error and sends nothing when a part is missing
void send_module_message(const VrcftModuleMessage& message, OscClient& client);

// Queues one "set" command per saved setting, e.g. {{"gui_OutputMultiplier", 1.5}}. Any thread, does not block
void queue_module_settings(OscQueue& queue, const Json& settings);

}  // namespace etvr
