#include "pipeline/background_mode.hpp"

namespace etvr {

bool TrackingGate::update(bool enabled, bool window_visible, bool game_running, double now) {
    if (!enabled || window_visible || game_running) {
        last_needed_ = now;
        return true;
    }
    // No value: started in the background, and nothing needed it yet
    return last_needed_ && now - *last_needed_ < grace_s_;
}

bool start_hidden(bool background_arg, const Settings& settings) {
    return background_arg && settings.gui_background_mode && settings.gui_setup_wizard_done;
}

}  // namespace etvr
