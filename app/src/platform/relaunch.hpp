// Starting a fresh copy of the app, for settings that apply at startup (utils/relaunch.py)
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "platform/process.hpp"

namespace etvr::relaunch {

inline constexpr const char* kRelaunchArg = "--relaunch";
// Added by Clear settings: the new copy starts on blank settings and opens the setup wizard
inline constexpr const char* kClearedArg = "--settings-cleared";
// The old copy's shutdown watchdog ends it within 8 s; leave room on top
inline constexpr double kLockWaitS = 20.0;

// {exe, --relaunch, extra_args...}
std::vector<std::string> relaunch_args(const std::vector<std::string>& extra_args = {});
// Starts the new copy, detached from this one, which the caller then shuts down. False (logged) when it can't
bool spawn(const std::vector<std::string>& extra_args = {}, const process::Spawner& spawner = process::spawn);
// Calls acquire() every 0.25 s until it returns true (the copy that started us has exited) or the time runs out. Blocks
bool acquire_after_relaunch(const std::function<bool()>& acquire, double timeout_s = kLockWaitS);

}  // namespace etvr::relaunch
