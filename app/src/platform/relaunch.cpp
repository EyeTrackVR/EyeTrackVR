#include "platform/relaunch.hpp"

#include <filesystem>

#include "core/clock.hpp"
#include "core/log.hpp"

namespace etvr::relaunch {
namespace {
const log::Logger logger("relaunch");
}

std::vector<std::string> relaunch_args(const std::vector<std::string>& extra_args) {
    std::vector<std::string> args = process::self_command({kRelaunchArg});
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return args;
}

bool spawn(const std::vector<std::string>& extra_args, const process::Spawner& spawner) {
    try {
        process::SpawnOptions options;
        options.args = relaunch_args(extra_args);
        options.detached = true;
        spawner(options);
        return true;
    } catch (const std::system_error& e) {
        logger.error("Could not start EyeTrackVR again: {}", e.what());
        return false;
    }
}

bool acquire_after_relaunch(const std::function<bool()>& acquire, double timeout_s) {
    const double deadline = now_s() + timeout_s;
    while (!acquire()) {
        if (now_s() >= deadline) return false;
        sleep_s(0.25);
    }
    return true;
}

}  // namespace etvr::relaunch
