// fixtures/calibration/overlay.json, made by golden/calibration_overlay.py
#pragma once
#include <fstream>

#include "core/config.hpp"

namespace etvr::test {

inline const Json& overlay_golden() {
    static const Json golden = Json::parse(std::ifstream(ETVR_FIXTURES "/calibration/overlay.json"));
    return golden;
}

inline Settings golden_settings() {
    const Json& stored = overlay_golden()["settings"];
    Settings settings;
    settings.gui_gaze_yaw_max_deg = stored["gui_gaze_yaw_max_deg"];
    settings.gui_gaze_pitch_up_deg = stored["gui_gaze_pitch_up_deg"];
    settings.gui_gaze_pitch_down_deg = stored["gui_gaze_pitch_down_deg"];
    settings.gui_model_variant = stored["gui_model_variant"];
    return settings;
}

}  // namespace etvr::test
