// Spoken prompts through the system's speech engine (the engine part of data_collection_tts.py)
#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "core/sync.hpp"
#include "platform/process.hpp"

namespace etvr::tts {

// Speaks on a background thread, one text at a time in call order. lang is a UI language code; fallback is the English text for
// a language without a voice ("": text). The event is set once spoken, failed, or (Linux without an engine) after the time a
// person needs to read it. Any thread; never throws
std::shared_ptr<Event> speak(const std::string& text, const std::string& lang = "en", const std::string& fallback = "");
// About how long a text takes to say, in seconds, 8 at most
double reading_seconds(const std::string& text);

// Tests: called on the caller's thread instead of speaking, the event is then already set. Empty restores the speech
void set_speech_hook(std::function<void(const std::string& text, const std::string& lang, const std::string& fallback)> hook);

// ---- What speak() runs, with a Runner in place of the engines. All block until spoken; false when nothing was spoken
// Linux: the bundled espeak-ng in bundled_dir (tools/tts, may be missing), then the system's engines in Python's order
bool speak_linux(const std::string& text, const std::string& lang, const std::string& fallback,
                 const std::filesystem::path& bundled_dir, const process::Runner& run);
bool speak_windows(const std::string& text, const std::string& lang, const std::string& fallback, const process::Runner& run);
bool speak_mac(const std::string& text, const process::Runner& run);

}  // namespace etvr::tts
