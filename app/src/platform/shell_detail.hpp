// The part of shell.cpp each system does its own way
#pragma once
#include <string>

namespace etvr::shell::detail {

// url has been checked. False when no browser starts
bool launch_browser(const std::string& url);

}  // namespace etvr::shell::detail
