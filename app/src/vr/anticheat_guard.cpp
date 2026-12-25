#include "vr/anticheat_guard.hpp"

#include <algorithm>

#include "core/log.hpp"
#include "platform/process.hpp"
#include "vr/openxr_layer_registration.hpp"
#include "vr/path_text.hpp"

namespace etvr {
namespace {
const log::Logger logger("anticheat_guard");
}

bool is_eac_process(std::string_view name) {
    const std::string lower = path_text::lower(name);
    return lower == "start_protected_game.exe" || lower.rfind("easyanticheat", 0) == 0 || lower.rfind("eac_launcher", 0) == 0;
}

bool eac_running() {
    if (!os::kIsWindows) return false;
    try {
        const auto names = process::list_names();
        return std::any_of(names.begin(), names.end(), is_eac_process);
    } catch (const std::exception& e) {  // a name that isn't valid UTF-16
        logger.debug("Could not look for Easy Anti-Cheat: {}", e.what());
        return false;
    }
}

LayerGuard::LayerGuard(LayerGuardDeps deps) : deps_(std::move(deps)) {
    if (!deps_.eac_running) deps_.eac_running = [] { return etvr::eac_running(); };
    if (!deps_.sync_layer) deps_.sync_layer = [](bool on) { openxr_layer::sync_quietly(on); };
}

LayerGuard::~LayerGuard() {
    stop_.set();
    if (thread_.joinable()) thread_.join();
}

bool LayerGuard::blocked() const {
    std::lock_guard lock(mutex_);
    return blocked_;
}

bool LayerGuard::seen() {
    const double now = deps_.clock();
    if (deps_.supported && deps_.eac_running()) seen_at_ = now;
    return now - seen_at_ < kEacReleaseS;
}

void LayerGuard::apply() { deps_.sync_layer(wanted_ && !blocked_); }

void LayerGuard::set_wanted(bool wanted) {
    std::lock_guard lock(mutex_);
    wanted_ = wanted;
    blocked_ = wanted && seen();
    if (blocked_) logger.info("Easy Anti-Cheat is running: the OpenXR eye gaze layer stays off until it closes");
    apply();
    if (wanted && deps_.supported && deps_.watch && !thread_.joinable() && !stop_.is_set()) thread_ = std::thread(&LayerGuard::run, this);
}

void LayerGuard::poll() {
    std::lock_guard lock(mutex_);
    if (!wanted_) return;
    const bool blocked = seen();
    if (blocked == blocked_) return;
    blocked_ = blocked;
    if (blocked) {
        logger.info("Easy Anti-Cheat game starting: OpenXR eye gaze layer off until it closes");
    } else {
        logger.info("Easy Anti-Cheat closed: OpenXR eye gaze layer back on");
    }
    apply();
}

void LayerGuard::run() {
    log::set_thread_name("anticheat-guard");
    while (!stop_.wait_for(kEacPollS)) {
        try {
            poll();
        } catch (const std::exception& e) {
            logger.error("Easy Anti-Cheat check failed: {}", e.what());
        }
    }
}

void LayerGuard::close() {
    stop_.set();
    std::thread watcher;
    {
        std::lock_guard lock(mutex_);
        watcher.swap(thread_);
    }
    if (watcher.joinable()) watcher.join();
    std::lock_guard lock(mutex_);
    if (deps_.supported && wanted_) {
        wanted_ = false;
        apply();
    }
}

}  // namespace etvr
