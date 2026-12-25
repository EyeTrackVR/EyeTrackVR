#include "platform/sound.hpp"

#include <utility>

#include "core/log.hpp"
#include "platform/process.hpp"
#ifdef _WIN32
#include "platform/win_util.hpp"

#include <mmsystem.h>
#endif

namespace etvr {
namespace {

const log::Logger logger("sound");

std::function<void(const std::filesystem::path&)>& hook() {
    static std::function<void(const std::filesystem::path&)> installed;
    return installed;
}

#ifdef _WIN32
void play(const std::filesystem::path& wav) { PlaySoundW(wav.c_str(), nullptr, SND_FILENAME | SND_ASYNC); }
#else
// paplay covers PulseAudio and PipeWire, aplay is the ALSA fallback, afplay is macOS
void play(const std::filesystem::path& wav) {
    static const std::string player = [] {
        for (const char* name : {"paplay", "aplay", "afplay"}) {
            if (const auto found = process::find_executable(name)) return found->native();
        }
        return std::string();
    }();
    if (player.empty()) return;
    process::SpawnOptions options;
    options.args = {player, wav.native()};
    options.env = process::host_environment();
    process::spawn(options);
}
#endif

}  // namespace

void play_sound(const std::filesystem::path& wav) {
    try {
        hook() ? hook()(wav) : play(wav);
    } catch (const std::exception& e) {
        logger.debug("Could not play a sound: {}", e.what());
    }
}

void set_sound_hook(std::function<void(const std::filesystem::path& wav)> installed) { hook() = std::move(installed); }

}  // namespace etvr
