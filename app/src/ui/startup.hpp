// The way from main() to the running app: helper processes, one copy per user, settings and language (the start of
// eyetrackapp.py and of its main())
#pragma once
#include <string>
#include <vector>

namespace etvr {

// args: the command line in UTF-8, without the program's name. Returns the process's exit code, or ends the process itself:
// a camera driver that hangs must not keep it
int run_app(const std::vector<std::string>& args);

}  // namespace etvr
