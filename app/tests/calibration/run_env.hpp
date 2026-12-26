// What a test of the overlay runs swaps out: the settings folder, the speakers and the messages to the user
#pragma once
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "core/calibration_state.hpp"
#include "core/config.hpp"
#include "core/i18n.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/sound.hpp"

namespace etvr::test {

// What the user hears when there is no overlay program
inline const std::string kOverlayMissing = os::kIsMac ? "dfr.state_unsupported" : "status.overlay_missing";

class RunEnv {
public:
    RunEnv() {
        i18n::init("en");
        set_sound_hook([this](const std::filesystem::path& wav) { add(sounds_, paths::to_utf8(wav.filename())); });
        calibration_state::set_user_notifier([this](std::string_view key) { add(notices_, std::string(key)); });
    }
    ~RunEnv() {
        set_sound_hook({});
        calibration_state::set_user_notifier(nullptr);
    }

    std::vector<std::string> sounds() const { return copy(sounds_); }    // file names
    std::vector<std::string> notices() const { return copy(notices_); }  // lang keys

    void block_settings_file() const { std::filesystem::create_directories(config.file() / "in the way"); }

private:
    void add(std::vector<std::string>& to, std::string text) {
        std::lock_guard lock(mutex_);
        to.push_back(std::move(text));
    }
    std::vector<std::string> copy(const std::vector<std::string>& of) const {
        std::lock_guard lock(mutex_);
        return of;
    }

    private_files::TempDir folder_{"etvr-calibration-"};
    mutable std::mutex mutex_;
    std::vector<std::string> sounds_, notices_;

public:
    ConfigStore config{folder_.path()};
};

}  // namespace etvr::test
