#include "calibration/next_refine_overlay.hpp"

#include <array>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/calibration_state.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/sound.hpp"
#include "platform/tts.hpp"

namespace etvr {
namespace {

const log::Logger logger("next_refine_overlay");

using refinement::CaptureAction;
using refinement::ExpressionCaptureController;

constexpr double kPollS = 0.05;
constexpr double kPromptGapS = 0.5;
constexpr double kSpeechTimeoutS = 15.0;
// A voice that was done sooner than this share of the reading time did not speak: the text then stays up to be read
constexpr double kSpokenShare = 0.5;

// The run must see the model's own expressions, and it records the passes
class RecordedModel {
public:
    explicit RecordedModel(NextRefinement& refinement) : refinement_(refinement) {
        refinement_.suspend_expression(true);
        refinement_.start_recording();
    }
    ~RecordedModel() {
        refinement_.suspend_expression(false);
        refinement_.stop_recording();
    }
    RecordedModel(const RecordedModel&) = delete;
    RecordedModel& operator=(const RecordedModel&) = delete;

private:
    NextRefinement& refinement_;
};

void log_eye(const char* name, const std::optional<refinement::EyeExpressionRefinement>& eye) {
    if (!eye) return;
    constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
    logger.info("NEXT expression refinement ({}): relaxed lid {:.3f} at the centre, closed end {:.3f}, relaxed brow {}, pupil range {}", name,
                eye->surface ? eye->surface->open_at({0.0, 0.0}) : kNan, eye->surface ? eye->surface->closed : kNan,
                eye->brow_neutral ? fmt::format("{:.3f}", *eye->brow_neutral) : "-",
                eye->pupil_range ? fmt::format("[{}, {}]", (*eye->pupil_range)[0], (*eye->pupil_range)[1]) : "None");
}

bool fit_expression(const NextRefinement& refinement, const ExpressionCaptureController& controller,
                    const std::vector<refinement::PassRecord>& frames, ConfigStore& config) {
    const auto state = refinement::fit_expression_refinement(controller.step_frames(frames), refinement.model(), refinement.feat_dim());
    if (!state) {
        logger.warning("NEXT expression refinement: not enough usable frames ({} recorded); kept the previous one.", frames.size());
        return false;
    }
    config.edit([&](Config& c) { c.settings.next_refine_expression = state->to_json(); });
    log_eye("l", state->left);
    log_eye("r", state->right);
    return true;
}

}  // namespace

std::string prompt_sentences(std::string_view text) {
    static constexpr std::string_view kSpace = " \t\r\v\f";
    static constexpr std::array<std::string_view, 9> kEnds = {".", "!", "?", ":", ";", ",", "\u3002", "\uFF01", "\uFF1F"};
    std::string out;
    while (!text.empty()) {
        const size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const size_t first = line.find_first_not_of(kSpace);
        if (first == std::string_view::npos) continue;
        line = line.substr(first, line.find_last_not_of(kSpace) - first + 1);
        if (!out.empty()) out += ' ';
        out += line;
        bool ended = false;
        for (const std::string_view mark : kEnds) ended |= line.ends_with(mark);
        if (!ended) out += '.';
    }
    return out;
}

SpokenPrompt speak_prompt(std::string_view key) {
    const std::string text = prompt_sentences(tr(key));
    auto done = tts::speak(text, i18n::active_language(), prompt_sentences(tr_english(key)));
    return {[done = std::move(done)] { return done->is_set(); }, tts::reading_seconds(text)};
}

void wait_spoken(Overlay& overlay, const SpokenPrompt& voice, const RunTools& tools) {
    const double started = tools.now();
    while (!voice.spoken() && tools.now() - started < kSpeechTimeoutS) overlay.pause(kPollS, tools.keep_going);
    const double elapsed = tools.now() - started;
    if (elapsed < kSpokenShare * voice.reading_s) overlay.pause(voice.reading_s - elapsed, tools.keep_going);
    overlay.pause(kPromptGapS, tools.keep_going);
}

void run_expression_capture(Overlay& overlay, ExpressionCaptureController& controller, const RunTools& tools, const PromptSpeaker& speak) {
    overlay.wait_for(kSigReady, tools.keep_going);
    overlay.send_text(kCmdText, tr("refine.intro"));
    wait_spoken(overlay, speak("refine.intro"), tools);
    overlay.send(kCmdStartPass);
    overlay.wait_for(kSigPassRunning, tools.keep_going);
    std::string shown;
    while (true) {
        std::optional<SpokenPrompt> voice;
        for (const CaptureAction& action : controller.tick(tools.now())) {
            if (action.kind == CaptureAction::Kind::Text) {
                if (action.value == shown) continue;
                overlay.send_text(kCmdText, tr(action.value));
                voice = speak(action.value);
                shown = action.value;
            } else if (action.kind == CaptureAction::Kind::Dot) {
                overlay.send(kCmdDot, {static_cast<float>(action.dot.x), static_cast<float>(action.dot.y)});
                overlay.wait_for(kSigDotHeld, tools.keep_going);
            } else if (action.kind == CaptureAction::Kind::Captured && action.value == refinement::kStepClosed) {
                // Closed eyes can't read that they may open again
                play_sound(paths::resource("assets/audio/completed.wav"));
            }
        }
        if (voice) wait_spoken(overlay, *voice, tools);
        if (controller.done()) break;
        overlay.pause(kPollS, tools.keep_going);
    }
    overlay.send(kCmdEndPass);
    overlay.wait_for(kSigPassEnded, tools.keep_going);
}

void reset_next_expression_refinement(ConfigStore& config) {
    config.edit([](Config& c) { c.settings.next_refine_expression.reset(); }, true);
    logger.info("NEXT expression refinement cleared.");
}

void next_expression_refine_overlay(ConfigStore& config, NextRefinement& refinement, bool notify, const RunTools& tools) {
    ExpressionCaptureController controller(refinement::expression_steps(config.get()->settings.gui_NEXT_refine_pupil));
    std::unique_ptr<Overlay> overlay;
    std::optional<RecordedModel> model;
    try {
        overlay = tools.launch({"interactive"}, kOverlayTimeoutS);
        model.emplace(refinement);
        std::optional<std::vector<refinement::PassRecord>> frames;
        try {
            run_expression_capture(*overlay, controller, tools);
            frames = refinement.stop_recording();
        } catch (const OverlayStopped&) {
            logger.info("NEXT expression refinement stopped.");
        }
        overlay->send(kCmdQuit);
        overlay->finish();
        overlay->close();
        model.reset();
        if (frames) {
            const bool fitted = fit_expression(refinement, controller, *frames, config);
            // One that is gone after a restart is no success
            if (!fitted || config.save()) announce(tools, tr(fitted ? "refine.applied" : "refine.not_applied"), fitted);
            if (!fitted && notify) calibration_state::notify_user("refine.failed");
        }
    } catch (const OverlayTimeout&) {
        logger.warning("NEXT expression refinement timed out before completion.");
    } catch (const OverlayError& e) {
        logger.warning("NEXT expression refinement overlay error ({}). Make sure SteamVR is running.", e.what());
        report_overlay_failure(e, overlay.get(), notify);
    } catch (const std::exception& e) {
        logger.error("NEXT expression refinement failed: {}", e.what());
    }
    model.reset();
    if (overlay) overlay->close();
}

}  // namespace etvr
