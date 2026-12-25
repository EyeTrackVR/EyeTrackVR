// The passes of a recording: how the overlay is driven through its dots, and the bursts
#include <exception>
#include <utility>

#include "contrib/collection_run.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"

namespace etvr::contrib {
namespace {

const log::Logger logger("data_collection_passes");

// Commands of the overlay's interactive mode that only a recording uses
constexpr int32_t kCmdPinDot = 113;  // + x, y: a dot that stays
constexpr int32_t kCmdUnpinDot = 114;
constexpr int32_t kCmdCenterDot = 120;
constexpr int32_t kCmdEndCenterDot = 121;
constexpr int32_t kCmdDim = 130;
constexpr int32_t kCmdBright = 131;
constexpr int32_t kCmdNeutralLight = 132;
constexpr int32_t kSigDotPinned = 21;
constexpr int32_t kSigLight = 22;

constexpr int kBlinkdotFrames = 15;  // at each dot, about 3 s of blinking
constexpr int kClosedRoamFrames = 25;
constexpr int kHeadsetShiftFrames = 25;
constexpr int kDilationFrames = 12;

}  // namespace

void CollectionRun::run_overlay_passes() {
    const auto& passes = overlay_passes();
    const int total = static_cast<int>(passes.size());
    for (int i = 0; i < total && !cancelled(); ++i) {
        // One failed pass must not end a session of many minutes
        try {
            run_overlay_pass(i, passes[i]);
        } catch (const std::exception& e) {
            logger.error("Overlay pass {}/{} ({}) failed; skipping to the next pass: {}", i + 1, total, passes[i].label_prefix, e.what());
            events_.status(tr("data_collection.status_pass_errored",
                              {{"current", std::to_string(i + 1)}, {"total", std::to_string(total)}, {"label", passes[i].label_prefix}}));
        }
    }
}

void CollectionRun::run_overlay_pass(int number, const OverlayPass& pass) {
    const int total = static_cast<int>(overlay_passes().size());
    const std::string spoken = std::string("pass_") + pass.key;
    events_.status(tr("data_collection.status_overlay_pass",
                      {{"current", std::to_string(number + 1)}, {"total", std::to_string(total)}, {"text", prompt_text(spoken)}}));
    events_.progress(number + 1, total);
    // The card comes before the voice: the overlay keeps it when the pass starts its dots
    overlay_->send_text(kCmdText, prompt_text(std::string("panel_") + pass.key));
    if (!wait_speech(*say(spoken))) return;

    drop_signals();
    overlay_->send(pass.command);

    // The overlay's own nine dots
    for (bool nine_done = false; !nine_done;) {
        if (cancelled()) return;
        const auto signal = overlay_->try_recv(0.1);
        if (!signal) continue;
        if (*signal >= 0 && *signal < static_cast<int32_t>(kOverlayPointNames.size()))
            capture(std::string(pass.label_prefix) + "_" + kOverlayPointNames[*signal]);
        else if (*signal == kSigPassRunning) nine_done = true;
        else if (*signal == kSigPassEnded) return;
    }

    // Then ours
    for (const DotPosition& dot : jittered_grid_positions(seed_, number, pass.jitter_count)) {
        if (cancelled()) return;
        overlay_->send(kCmdDot, {static_cast<float>(dot.x), static_cast<float>(dot.y)});
        if (wait_signal(kSigDotHeld, 8.0) && !cancelled()) capture(dot_label(pass.label_prefix, dot));
    }
    if (cancelled()) return;
    overlay_->send(kCmdEndPass);
    wait_signal(kSigPassEnded, 5.0);
}

void CollectionRun::run_headset_shift_pass() {
    status("data_collection.status_headset_shift");
    overlay_->send(kCmdCenterDot);
    overlay_->send_text(kCmdText, prompt_text("headset_shift_panel"));
    if (!wait_speech(*say("headset_shift")) || !hold(0.5)) return;
    burst("hshift_center", kHeadsetShiftFrames, output_dir_);
    overlay_->send(kCmdEndCenterDot);
    wait_signal(kSigPassEnded, 5.0);
}

// The same gaze under a dim and a bright backdrop. The pictures show the lighting, not a measured pupil size
void CollectionRun::run_dilation_reference_pass() {
    const paths::fs::path folder = output_dir_ / "DILATION_REFERENCE";
    const auto restore = [this] {
        overlay_->send(kCmdNeutralLight);
        overlay_->send(kCmdEndCenterDot);
    };
    try {
        overlay_->send(kCmdCenterDot);
        overlay_->send_text(kCmdText, prompt_text("center_dot_panel"));
        for (const auto& [command, label] : {std::pair{kCmdDim, "dilation_dim"}, std::pair{kCmdBright, "dilation_bright"}}) {
            if (cancelled()) break;
            overlay_->send(command);
            if (!wait_signal(kSigLight, 2.5)) {
                if (!cancelled()) logger.warning("Overlay does not support dilation illumination; skipping reference pass");
                break;
            }
            paths::fs::create_directories(folder);
            hold(3.0);  // for the pupils to adapt
            burst(label, kDilationFrames, folder);
        }
    } catch (...) {
        restore();
        throw;
    }
    restore();
}

void CollectionRun::run_blinkdot_pass() {
    status("data_collection.status_blinkdot");
    overlay_->send_text(kCmdText, prompt_text("blinkdot_panel"));
    if (!wait_speech(*say("blinkdot"))) return;

    for (const DotPosition& dot : blinkdot_positions(seed_)) {
        if (cancelled()) break;
        drop_signals();
        overlay_->send(kCmdPinDot, {static_cast<float>(dot.x), static_cast<float>(dot.y)});
        if (!wait_signal(kSigDotPinned, 2.0)) {
            if (cancelled()) return;
            logger.warning("Blinkdot pass: no pin ack from overlay (old exe?); skipping pass.");
            status("data_collection.status_blinkdot_skipped");
            return;
        }
        hold(1.2);  // for the dot to appear and the user to look at it and start blinking
        burst(dot_label("blinkdot", dot), kBlinkdotFrames, output_dir_);
    }
    overlay_->send(kCmdUnpinDot);
    overlay_->send(kCmdHideText);
}

void CollectionRun::run_blink_pass_no_overlay() {
    status("data_collection.status_blinkdot");
    if (wait_speech(*say("blink_no_overlay"))) burst(dot_label("blinkdot", {0.0, 0.0}), kBlinkdotFrames * 2, output_dir_);
}

void CollectionRun::run_closed_roam_pass() {
    status("data_collection.status_closed_roam");
    if (use_overlay_) overlay_->send_text(kCmdText, prompt_text("closed_roam_panel"));
    if (!wait_speech(*say("closed_roam")) || !hold(0.5)) return;
    burst("closed_roam", kClosedRoamFrames, output_dir_);
    if (use_overlay_) overlay_->send(kCmdHideText);
}

}  // namespace etvr::contrib
