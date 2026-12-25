#include "platform/tts.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"

namespace etvr::tts {
namespace {

const log::Logger logger("data_collection_tts");

// True when the program exists and ends cleanly
bool succeeds(const process::Runner& run, const std::vector<std::string>& command, double timeout_s, process::Environment env,
              const std::string& input = "") {
    process::RunOptions options;
    options.timeout_s = timeout_s;
    options.env = std::move(env);
    options.input = input;
    try {
        const process::RunResult result = run(command, options);
        return !result.timed_out && result.code == 0;
    } catch (const std::system_error& e) {
        logger.debug("Speaking the prompt failed: {}", e.what());
        return false;
    }
}

// espeak voice names where they differ from the UI language code
std::string espeak_voice(const std::string& lang) { return lang == "zh" ? "cmn" : lang == "pt" ? "pt-br" : lang; }

// The text travels in environment variables, never inside the script
constexpr const char* kWindowsScript =
    "Add-Type -AssemblyName System.Speech; "
    "$s = New-Object System.Speech.Synthesis.SpeechSynthesizer; "
    "$t = $env:ETVR_TTS_TEXT; "
    "function Pick($c) { $s.GetInstalledVoices() | Where-Object { $_.Enabled -and "
    "$_.VoiceInfo.Culture.TwoLetterISOLanguageName -eq $c } | Select-Object -First 1 }; "
    "$v = Pick $env:ETVR_TTS_LANG; "
    "if (-not $v -and $env:ETVR_TTS_LANG -ne 'en') { $t = $env:ETVR_TTS_FALLBACK; $v = Pick 'en' }; "
    "if ($v) { $s.SelectVoice($v.VoiceInfo.Name) }; "
    "$s.Speak($t)";

struct Prompt {
    std::string text, lang, fallback;
    std::shared_ptr<Event> done;
};

// Owns the speaking thread. The end of the app cuts the current prompt off and drops the rest
class Speaker {
public:
    Speaker() : thread_([this] { work(); }) {}
    ~Speaker() {
        {
            std::lock_guard lock(mutex_);
            stop_.set();
        }
        added_.notify_all();
        thread_.join();
    }
    void add(Prompt prompt) {
        {
            std::lock_guard lock(mutex_);
            prompts_.push_back(std::move(prompt));
        }
        added_.notify_all();
    }

private:
    void work() {
        log::set_thread_name("tts");
        for (;;) {
            std::unique_lock lock(mutex_);
            added_.wait(lock, [this] { return stop_.is_set() || !prompts_.empty(); });
            if (prompts_.empty()) return;
            const Prompt prompt = std::move(prompts_.front());
            prompts_.pop_front();
            lock.unlock();
            if (!stop_.is_set()) say(prompt);
            prompt.done->set();
        }
    }

    void say(const Prompt& prompt) {
        const process::Runner run = [this](const std::vector<std::string>& args, process::RunOptions options) {
            options.cancel = &stop_;
            return process::run(args, options);
        };
        try {
            if (os::kIsWindows) {
                speak_windows(prompt.text, prompt.lang, prompt.fallback, run);
            } else if (os::kIsMac) {
                speak_mac(prompt.text, run);
            } else if (!speak_linux(prompt.text, prompt.lang, prompt.fallback, paths::resource("tools/tts"), run)) {
                stop_.wait_for(reading_seconds(prompt.text));
            }
        } catch (const std::exception& e) {
            logger.debug("Speaking the prompt failed: {}", e.what());
        }
    }

    Event stop_;
    std::mutex mutex_;
    std::condition_variable added_;
    std::deque<Prompt> prompts_;
    std::thread thread_;
};

std::function<void(const std::string&, const std::string&, const std::string&)>& hook() {
    static std::function<void(const std::string&, const std::string&, const std::string&)> installed;
    return installed;
}

// Python's str.split() and str.isspace()
bool is_space(char32_t c) {
    return (c >= 9 && c <= 13) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
           c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

}  // namespace

double reading_seconds(const std::string& text) {
    // Words for spaced scripts, characters for Chinese and Japanese
    int characters = 0, words = 0;
    bool in_word = false;
    for (size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        const size_t length = lead < 0xC0 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        char32_t c = length == 1 ? lead : lead & (0x7Fu >> length);
        for (size_t k = 1; k < length && i + k < text.size(); ++k) c = (c << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        i += length;
        ++characters;
        const bool space = is_space(c);
        if (!space && !in_word) ++words;
        in_word = !space;
    }
    return std::min(8.0, 0.6 + std::max(0.4 * words, 0.06 * characters));
}

std::shared_ptr<Event> speak(const std::string& text, const std::string& lang, const std::string& fallback) {
    auto done = std::make_shared<Event>();
    const std::string language = lang.empty() ? "en" : lang;
    const std::string english = fallback.empty() ? text : fallback;
    try {
        if (hook()) {
            hook()(text, language, english);
            done->set();
        } else {
            paths::resource_dir();  // made before the speaker, so that it is there until the speaker's thread has ended
            static Speaker speaker;
            speaker.add({text, language, english, done});
        }
    } catch (const std::exception& e) {
        logger.debug("Speaking the prompt failed: {}", e.what());
        done->set();
    }
    return done;
}

void set_speech_hook(std::function<void(const std::string& text, const std::string& lang, const std::string& fallback)> installed) {
    hook() = std::move(installed);
}

bool speak_linux(const std::string& text, const std::string& lang, const std::string& fallback, const std::filesystem::path& bundled_dir,
                 const process::Runner& run) {
    constexpr double kTimeoutS = 20.0;
    const std::string voice = espeak_voice(lang);
    const std::string english = fallback.empty() ? text : fallback;
    const std::string bundled = paths::to_utf8(bundled_dir / "espeak-ng");
    if (process::find_executable(bundled)) {
        process::Environment env = process::environment();
        env["ESPEAK_DATA_PATH"] = paths::to_utf8(bundled_dir);
        env["LD_LIBRARY_PATH"] = paths::to_utf8(bundled_dir / "lib");
        if (succeeds(run, {bundled, "-v", voice, text}, kTimeoutS, env)) return true;
        if (lang != "en" && succeeds(run, {bundled, "-v", "en", english}, kTimeoutS, env)) return true;
    }
    const process::Environment env = process::host_environment();
    // espeak first: spd-say can exit 0 when speech-dispatcher has no working synthesizer
    std::vector<std::vector<std::string>> commands;
    if (lang != "en") commands = {{"espeak-ng", "-v", voice, text}, {"espeak", "-v", voice, text}, {"spd-say", "--wait", "-l", lang, text}};
    const std::string& spoken = lang == "en" ? text : english;  // no voice for this language: say it in English
    commands.insert(commands.end(), {{"espeak-ng", spoken}, {"espeak", spoken}, {"spd-say", "--wait", spoken}});
    for (const auto& command : commands) {
        if (succeeds(run, command, kTimeoutS, env)) return true;
    }
    if (succeeds(run, {"festival", "--tts"}, kTimeoutS, env, spoken)) return true;
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        logger.warning(
            "No working text-to-speech engine: data collection prompts are shown but not spoken. "
            "Install espeak-ng (or speech-dispatcher with a voice) to hear them.");
    }
    return false;
}

bool speak_windows(const std::string& text, const std::string& lang, const std::string& fallback, const process::Runner& run) {
    process::Environment env = process::environment();
    env["ETVR_TTS_TEXT"] = text;
    env["ETVR_TTS_LANG"] = lang.empty() ? "en" : lang;
    env["ETVR_TTS_FALLBACK"] = fallback.empty() ? text : fallback;
    return succeeds(run, {"powershell", "-NoProfile", "-Command", kWindowsScript}, 20.0, std::move(env));
}

bool speak_mac(const std::string& text, const process::Runner& run) {
    return succeeds(run, {"say", text}, 10.0, process::environment());
}

}  // namespace etvr::tts
