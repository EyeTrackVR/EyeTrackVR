// The app's sound effects (utils/misc_utils.PlaySound)
#pragma once
#include <filesystem>
#include <functional>

namespace etvr {

// Plays a WAV file in the background, e.g. play_sound(paths::resource("assets/audio/completed.wav")). On Windows it cuts off the
// one still playing. Any thread; returns at once and never throws: without a player nothing is heard
void play_sound(const std::filesystem::path& wav);
// Tests: called instead of playing. Empty restores the speakers. Not while another thread plays
void set_sound_hook(std::function<void(const std::filesystem::path& wav)> hook);

}  // namespace etvr
