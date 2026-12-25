// The guided expression run: spoken prompts and dots in the headset, then a fit of the user's lids, brows and pupils
// (next_refine_overlay.py). The fit and the order of the steps are in next/next_refinement
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "calibration/overlay_launch.hpp"
#include "calibration/run_tools.hpp"
#include "core/config.hpp"
#include "next/next_refinement.hpp"

namespace etvr {

// The whole run. Stores Settings::next_refine_expression and saves when the fit worked, else keeps the previous one.
// Blocks for a minute or so: on its own thread, with the overlay taken (OverlayRuns does both). Failures are logged and,
// with notify, told to the user; nothing is thrown
void next_expression_refine_overlay(ConfigStore& config, NextRefinement& refinement, bool notify, const RunTools& tools);

// Drops the refinement and saves (throws what ConfigStore::save throws). Whether there is one: Settings::next_refine_expression
void reset_next_expression_refinement(ConfigStore& config);

// ---- The steps, for tests ----

struct SpokenPrompt {
    std::function<bool()> spoken;  // true once the voice is done, or could not speak
    double reading_s = 0.0;        // about how long the text takes to say
};
// Starts to speak a lang key's text and returns at once
using PromptSpeaker = std::function<SpokenPrompt(std::string_view key)>;
SpokenPrompt speak_prompt(std::string_view key);
// The lines of a text as sentences, so the voice pauses between them
std::string prompt_sentences(std::string_view text);

// Drives the overlay through the controller's steps until it is done. Throws what Overlay throws
void run_expression_capture(Overlay& overlay, refinement::ExpressionCaptureController& controller, const RunTools& tools,
                            const PromptSpeaker& speak = speak_prompt);
// Blocks until the prompt was spoken (15 s at most), or shown for as long as it takes to read, and a short gap more
void wait_spoken(Overlay& overlay, const SpokenPrompt& voice, const RunTools& tools);

}  // namespace etvr
