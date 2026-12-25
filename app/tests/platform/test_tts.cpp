#include <algorithm>
#include <fstream>

#include "core/paths.hpp"
#include "doctest.h"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/sound.hpp"
#include "platform/tts.hpp"

using namespace etvr;
using Args = std::vector<std::string>;

namespace {

struct FakeRunner {
    struct Call {
        Args args;
        process::RunOptions options;
    };
    std::vector<Call> calls;
    std::function<bool(const Args&)> works = [](const Args&) { return false; };

    process::Runner runner() {
        return [this](const Args& args, const process::RunOptions& options) {
            calls.push_back({args, options});
            process::RunResult result;
            result.code = works(args) ? 0 : 1;
            return result;
        };
    }
    std::vector<Args> commands() const {
        std::vector<Args> all;
        for (const Call& call : calls) all.push_back(call.args);
        return all;
    }
};

}  // namespace

TEST_CASE("the engines are tried in order: the voice of the language first, then the English text") {
    FakeRunner fake;
    CHECK_FALSE(tts::speak_linux("看左边", "zh", "Look left", "/no/tts", fake.runner()));
    CHECK(fake.commands() == std::vector<Args>{{"espeak-ng", "-v", "cmn", "看左边"},
                                               {"espeak", "-v", "cmn", "看左边"},
                                               {"spd-say", "--wait", "-l", "zh", "看左边"},
                                               {"espeak-ng", "Look left"},
                                               {"espeak", "Look left"},
                                               {"spd-say", "--wait", "Look left"},
                                               {"festival", "--tts"}});
    CHECK(fake.calls.back().options.input == "Look left");
    CHECK(fake.calls.back().options.timeout_s == 20.0);

    FakeRunner english;
    english.works = [](const Args& args) { return args[0] == "espeak"; };
    CHECK(tts::speak_linux("Look left", "en", "", "/no/tts", english.runner()));
    CHECK(english.commands() == std::vector<Args>{{"espeak-ng", "Look left"}, {"espeak", "Look left"}});
}

#ifndef _WIN32
TEST_CASE("the bundled espeak speaks first, with its own libraries") {
    const private_files::TempDir dir("etvr-tts-");
    const std::string exe = (dir.path() / "espeak-ng").string();
    std::ofstream(exe) << "";
    std::filesystem::permissions(exe, std::filesystem::perms::owner_all);
    FakeRunner fake;
    fake.works = [](const Args& args) { return args[2] == "en"; };  // German isn't installed here
    CHECK(tts::speak_linux("Schau nach links", "de", "Look left", dir.path(), fake.runner()));
    CHECK(fake.commands() == std::vector<Args>{{exe, "-v", "de", "Schau nach links"}, {exe, "-v", "en", "Look left"}});
    CHECK(fake.calls[0].options.env->at("ESPEAK_DATA_PATH") == dir.path().string());
    CHECK(fake.calls[0].options.env->at("LD_LIBRARY_PATH") == (dir.path() / "lib").string());
}
#endif

TEST_CASE("on Windows the text travels in the environment, never in the script") {
    FakeRunner fake;
    fake.works = [](const Args&) { return true; };
    CHECK(tts::speak_windows("Schau'; exit", "de", "Look left", fake.runner()));
    const auto& call = fake.calls.at(0);
    CHECK(call.args[0] == "powershell");
    CHECK(std::none_of(call.args.begin(), call.args.end(), [](const std::string& a) { return a.find("Schau") != std::string::npos; }));
    CHECK(call.options.env->at("ETVR_TTS_TEXT") == "Schau'; exit");
    CHECK(call.options.env->at("ETVR_TTS_LANG") == "de");
    CHECK(call.options.env->at("ETVR_TTS_FALLBACK") == "Look left");
}

TEST_CASE("an engine that isn't installed or hangs counts as not spoken") {
    const process::Runner missing = [](const Args&, const process::RunOptions&) -> process::RunResult {
        throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory));
    };
    CHECK_FALSE(tts::speak_mac("Look left", missing));
    const process::Runner hangs = [](const Args&, const process::RunOptions&) {
        process::RunResult result;
        result.timed_out = true;
        return result;
    };
    CHECK_FALSE(tts::speak_mac("Look left", hangs));
}

TEST_CASE("reading time scales with the prompt") {
    // Values from data_collection_tts._reading_seconds
    CHECK(tts::reading_seconds("Captured") == doctest::Approx(1.08));
    CHECK(tts::reading_seconds("Look up and to the left and squint") == doctest::Approx(3.8));
    CHECK(tts::reading_seconds("向左看并眯眼睛") == doctest::Approx(1.02));
    CHECK(tts::reading_seconds("左　右 é") == doctest::Approx(1.8));  // an ideographic space parts words too
    CHECK(tts::reading_seconds(std::string(500, 'a')) == 8.0);
}

#ifndef _WIN32
TEST_CASE("prompts are spoken one after the other and each one tells when it is over") {
    // Stands in for the system's speech engine: "say" on macOS, "espeak-ng" on Linux
    const private_files::TempDir dir("etvr-tts-");
    const auto engine = dir.path() / (os::kIsMac ? "say" : "espeak-ng");
    const auto log = dir.path() / "log";
    std::ofstream(engine) << "#!/bin/sh\necho \"begin $1\" >> '" << log.string() << "'\nsleep 0.1\necho \"end $1\" >> '" << log.string() << "'\n";
    std::filesystem::permissions(engine, std::filesystem::perms::owner_all);
    const std::string before = paths::env("PATH");
    os::set_env("PATH", dir.path().string() + ":" + before);
    const auto first = tts::speak("one"), second = tts::speak("two");
    CHECK(second->wait_for(10));
    CHECK(first->is_set());
    os::set_env("PATH", before);
    CHECK(paths::read_file(log) == "begin one\nend one\nbegin two\nend two\n");
}
#endif

TEST_CASE("hooks take the place of the speakers") {
    std::string said;
    tts::set_speech_hook([&](const std::string& text, const std::string& lang, const std::string& fallback) { said = text + "|" + lang + "|" + fallback; });
    CHECK(tts::speak("Regarde", "fr", "Look")->is_set());
    CHECK(said == "Regarde|fr|Look");
    tts::set_speech_hook(nullptr);

    std::filesystem::path played;
    set_sound_hook([&](const std::filesystem::path& wav) { played = wav; });
    play_sound("done.wav");
    CHECK(played == "done.wav");
    set_sound_hook([](const std::filesystem::path&) { throw std::runtime_error("no speakers"); });
    CHECK_NOTHROW(play_sound("done.wav"));
    set_sound_hook(nullptr);
}
