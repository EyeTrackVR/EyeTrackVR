// Changes camera settings by the names they have in the settings file
#pragma once
#include "core/config.hpp"

namespace etvr::pipeline_test {

inline void set_camera(ConfigStore& store, EyeId eye, const Json& fields) {
    store.edit([&](Config& config) {
        Json all = to_json(config);
        all[eye == EyeId::Left ? "left_eye" : "right_eye"].update(fields);
        config = config_from_json(std::move(all));
    });
}

}  // namespace etvr::pipeline_test
