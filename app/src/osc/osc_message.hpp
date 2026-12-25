// What the tracking threads and the settings page hand to the OSC sender (osc/osc_message.py)
#pragma once
#include <optional>
#include <string>
#include <variant>

#include "core/eye.hpp"
#include "core/sync.hpp"
#include "osc/osc_codec.hpp"

namespace etvr {

struct EyeInfoMessage {
    EyeId eye = EyeId::Right;
    EyeInfo info;
};
struct EyebrowMessage {
    EyeId eye = EyeId::Right;
    double brow = 0.5;  // 0..1, 0.5 neutral. NaN holds the last brow
};
// For the ETVR module inside VRCFaceTracking: sent as /command/<command>/<field>/
struct VrcftModuleMessage {
    std::string command;
    std::string field;
    std::optional<OscArg> value;
};
using OscMessage = std::variant<EyeInfoMessage, EyebrowMessage, VrcftModuleMessage>;

// Shared by both eye threads and the UI. Producers use push_latest(): it never blocks and drops the oldest when full
using OscQueue = BoundedQueue<OscMessage>;
inline constexpr size_t kOscQueueSize = 10;

}  // namespace etvr
