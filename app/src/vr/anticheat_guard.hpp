// Keeps EyeTrackVR's OpenXR layer out of Easy Anti-Cheat games, which refuse to start with an unsigned DLL loaded
// (ovr/anticheat_guard.py)
#pragma once
#include <functional>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>

#include "core/clock.hpp"
#include "core/sync.hpp"
#include "platform/os.hpp"

namespace etvr {

inline constexpr double kEacPollS = 0.5;
inline constexpr double kEacReleaseS = 10.0;  // the launcher can exit a moment before the service is up

// Its launcher or service, by process name in any case
bool is_eac_process(std::string_view name);
// False off Windows and when the processes can't be listed. Any thread
bool eac_running();

struct LayerGuardDeps {
    bool supported = os::kIsWindows;       // elsewhere the layer simply follows set_wanted()
    std::function<bool()> eac_running;     // empty: the one above
    std::function<void(bool)> sync_layer;  // empty: openxr_layer::sync_quietly. Called under the guard's lock
    std::function<double()> clock = now_s;
    bool watch = true;  // false: no thread, the test calls poll()
};

// Installs the layer while it is wanted and no Easy Anti-Cheat game is starting or running. Thread-safe
class LayerGuard {
public:
    explicit LayerGuard(LayerGuardDeps deps = {});
    ~LayerGuard();  // joins the thread, leaves the layer as it is
    LayerGuard(const LayerGuard&) = delete;
    LayerGuard& operator=(const LayerGuard&) = delete;

    // Applies it before returning (registry or files), and watches the processes from the first true on
    void set_wanted(bool wanted);
    // One check; the thread does this every kEacPollS
    void poll();
    // App exit. On Windows the layer goes too: with the app closed nothing could take it out of a game's way.
    // The guard doesn't watch again after it. Idempotent
    void close();
    bool blocked() const;

private:
    bool seen();
    void apply();
    void run();

    LayerGuardDeps deps_;
    mutable std::mutex mutex_;  // everything below but stop_
    bool wanted_ = false;
    bool blocked_ = false;
    double seen_at_ = -std::numeric_limits<double>::infinity();
    Event stop_;
    std::thread thread_;
};

}  // namespace etvr
