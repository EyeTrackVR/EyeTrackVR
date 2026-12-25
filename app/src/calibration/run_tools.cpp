#include "calibration/run_tools.hpp"

#include <memory>

#include "core/calibration_state.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/sound.hpp"

namespace etvr {
namespace {

const log::Logger logger("overlay_launch");

constexpr double kToastTimeoutS = 8.0;

}  // namespace

RunTools RunTools::real() {
    RunTools tools;
    tools.launch = [](const std::vector<std::string>& args, double timeout_s) { return launch_overlay(args, timeout_s); };
    tools.supports = [](std::string_view mode) { return overlay_supports(mode); };
    tools.keep_going = calibration_state::overlay_keep_going;
    tools.now = now_s;
    tools.sleep = sleep_s;
    tools.log_dir = log::directory();
    return tools;
}

bool show_toast(const RunTools& tools, const std::string& text, bool success, const KeepGoing& keep_going,
                const std::function<void()>& on_shown) {
    // A program without the mode would run its default calibration, grey backdrop and all
    if (text.empty() || !tools.supports("toast")) return false;
    try {
        const std::unique_ptr<Overlay> overlay = tools.launch({"toast", "--backend=openvr"}, kToastTimeoutS);
        overlay->wait_for(kSigReady, keep_going);
        overlay->send_text(success ? kCmdText : kCmdTextPlain, headset_text({text}));
        if (on_shown) on_shown();
        overlay->finish();
        overlay->close();
        return true;
    } catch (const OverlayStopped&) {
        return false;
    } catch (const OverlayError& e) {
        logger.debug("Overlay notice not shown: {}", e.what());
        return false;
    }
}

void announce(const RunTools& tools, const std::string& text, bool success, const KeepGoing& keep_going) {
    bool played = !success;
    const auto chime = [&] {
        if (!played) play_sound(paths::resource("assets/audio/applied.wav"));
        played = true;
    };
    show_toast(tools, text, success, keep_going, chime);
    chime();
}

}  // namespace etvr
