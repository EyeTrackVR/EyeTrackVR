// What process_posix.cpp and process_win.cpp share
#pragma once
#include "platform/process.hpp"

namespace etvr::process::detail {

// Throws std::system_error for an empty command and for text with a NUL, which would cut an argument short
void check_command(const std::vector<std::string>& args);
// run()'s end: waits for the child until deadline (now_s(), infinity: none) or cancel, then kills it
void finish(Child& child, double deadline, const Event* cancel, RunResult& result);

}  // namespace etvr::process::detail
