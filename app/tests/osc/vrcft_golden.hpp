// The Python app's own pyvrcft output (tests/golden/osc_vrcft.py)
#pragma once
#include <fstream>
#include <string>

#include "core/config.hpp"
#include "osc/avatar.hpp"

namespace etvr::osc_test {

inline const Json& vrcft_golden() {
    static const Json data = Json::parse(std::ifstream(ETVR_FIXTURES "/osc/osc_vrcft.json"));
    return data;
}

inline vrcft::AvatarParameter parameter(const std::string& name, vrcft::ParamType type = vrcft::ParamType::Float) {
    return {name.substr(name.rfind('/') + 1), "/avatar/parameters/" + name, type};
}

}  // namespace etvr::osc_test
