// What a guided recording asks for: the spoken prompts, the overlay passes and where the dots go
// (the tables of data_collection.py and data_collection_passes.py, and the prompts of data_collection_tts.py). Any thread
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/sync.hpp"

namespace etvr::contrib {

// A data_collection_prompts line in the UI's language
std::string prompt_text(std::string_view key);
// Speaks that line and returns at once. The event is set when the speech is over, however it went (tts::speak)
std::shared_ptr<Event> say(std::string_view key);

// Labels name the training files: English, unique, never translated. Keys are in data_collection_prompts
struct CollectionPrompt {
    bool has_dot;  // one of the overlay's dots covers it, so it is only spoken without the overlay
    const char* label;
    const char* key;
};
const std::vector<CollectionPrompt>& collection_prompts();  // PROMPT_DATA

struct OverlayPass {
    int32_t command;
    const char* label_prefix;
    const char* key;  // "pass_<key>" is spoken, "panel_<key>" shown
    int jitter_count;
};
const std::vector<OverlayPass>& overlay_passes();  // OVERLAY_PASSES
inline constexpr std::array<const char*, 9> kOverlayPointNames = {"upper_left", "up",         "upper_right", "right", "lower_right",
                                                                  "down",       "lower_left", "left",        "center"};

// Overlay coordinates: -1..1, x right, y up, rounded to 3 decimals
struct DotPosition {
    double x;
    double y;
};
// The same numbers as Python's random.Random(f"{seed}:{pass_index}") and random.Random(f"{seed}:blinkdot") give
std::vector<DotPosition> jittered_grid_positions(std::string_view session_seed, int pass_index, int n = 22, double jitter = 0.12);
std::vector<DotPosition> blinkdot_positions(std::string_view session_seed);
// "<prefix>_x+0.123_y-0.456"
std::string dot_label(std::string_view prefix, DotPosition dot);

}  // namespace etvr::contrib
