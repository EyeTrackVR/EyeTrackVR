// What an eye's tracking puts out: the gaze dot with a ring for the pupil, and bars for the eyelid and the eyebrow (output_viz.py)
#pragma once
#include <cui/cui.h>

#include "core/eye.hpp"

namespace etvr::ui {

// The height that belongs to a width
float output_visualizer_height(float width);
// info nullptr: nothing is tracked yet, so only the empty panel and bars. A failed frame says "No track". 200 points wide is
// the full size; the marks shrink with it
void output_visualizer(cui_ctx* ctx, const char* id, const EyeInfo* info, float width);

void output_legend(cui_ctx* ctx, bool brows);

}  // namespace etvr::ui
