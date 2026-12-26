// Core ML: a model is made once, then loaded without ONNX Runtime, and made again when something is wrong with it
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <string_view>

#include <nlohmann/json.hpp>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "real_models.hpp"
#include "trackers/core_ml_session.hpp"

using namespace etvr;

namespace {

namespace fs = std::filesystem;

// A home folder of its own while it lives
struct HomeDir {
    private_files::TempDir own{"etvr-trackers-"};
    fs::path path = own.path();
    std::string before = paths::env("HOME");
    HomeDir() { setenv("HOME", path.c_str(), 1); }
    ~HomeDir() { setenv("HOME", before.c_str(), 1); }
};

// One for all tests that take LEAP's model from the cache. Making it takes most of a second, also at another place
struct FilledHome : HomeDir {
    FilledHome() {
        static private_files::TempDir shared("etvr-trackers-");
        path = shared.path();
        setenv("HOME", path.c_str(), 1);
        pfld(true);
    }
};

// Collects the log while it lives
struct LogText {
    mutable std::mutex mutex;
    std::string text;
    LogText() {
        log::set_sink([this](log::Level, std::string_view, std::string_view message) {
            const std::lock_guard lock(mutex);
            text += std::string(message) + "\n";
        });
    }
    ~LogText() { log::set_sink(nullptr); }
    bool has(std::string_view part) const {
        const std::lock_guard lock(mutex);
        return text.find(part) != std::string::npos;
    }
};

std::vector<fs::path> cached(const HomeDir& home, std::string_view name) {
    std::vector<fs::path> found;
    for (const auto& entry : fs::recursive_directory_iterator(home.path / "Library/Caches/EyeTrackVR/Core ML")) {
        if (entry.path().filename() == name) found.push_back(entry.path());
    }
    return found;
}

constexpr std::string_view kDirect = " runs on Core ML\n", kCompared = "ms with Core ML", kSlower = " runs on the CPU: ";

}  // namespace

TEST_CASE("a model that Core ML ran faster agrees with the CPU, needs no ONNX Runtime at the next start, and answers the same") {
    const HomeDir home;
    std::vector<float> eye, maps;
    {
        const LogText log;
        const auto leap = pfld(true), accelerated = daddy(true);
        check_like_the_cpu(*leap, *accelerated);
        eye = landmarks(*leap);
        maps = heatmaps(*accelerated, "eye_side.png");
        CHECK_FALSE(log.has(kDirect));
        if (log.has(kSlower)) return;  // no Neural Engine here
    }
    const auto ready = cached(home, "ready");
    REQUIRE(ready.size() == 2);
    {
        const LogText log;
        CHECK(landmarks(*pfld(true)) == eye);
        CHECK(heatmaps(*daddy(true), "eye_side.png") == maps);
        CHECK(log.has("pfld-sim" + std::string(kDirect)));
        CHECK(log.has("daddy230210" + std::string(kDirect)));
        CHECK_FALSE(log.has(kCompared));
    }
    // Another macOS or app: Core ML may take a second then, so ONNX Runtime starts on the CPU
    for (const auto& file : ready) {
        std::string proof = paths::read_file(file);
        proof.replace(proof.find("\"system\": \"") + 11, 1, "x");
        paths::atomic_write(file, proof);
    }
    const LogText log;
    CHECK(landmarks(*pfld(true)) == eye);
    CHECK_FALSE(log.has(kDirect));
    CHECK(log.has(kCompared));
}

TEST_CASE("a compiled Core ML model is taken only with the expected inputs and outputs, and serves both eyes at once") {
    const FilledHome home;
    const std::vector<float> expected = landmarks(*pfld(true));
    const auto ready = cached(home, "ready").at(0);
    if (fs::file_size(ready) == 0) return;  // no Neural Engine here
    const auto compiled = cached(home, "model.espresso.weights").at(0).parent_path();
    const nlohmann::json proof = nlohmann::json::parse(paths::read_file(ready));
    const auto infos = [&](const char* which) {
        std::vector<TensorInfo> all;
        for (const auto& info : proof.at(which)) all.push_back({info.at(0), TensorType::Float32, info.at(1)});
        return all;
    };
    const std::vector<TensorInfo> inputs = infos("inputs"), outputs = infos("outputs");
    CHECK_NOTHROW(CoreMlSession(compiled, inputs, outputs));
    auto other = outputs;
    other[0].name = "other";
    CHECK_THROWS_AS(CoreMlSession(compiled, inputs, other), std::runtime_error);
    other = inputs;
    other[0].shape.back() /= 2;
    CHECK_THROWS_AS(CoreMlSession(compiled, other, outputs), std::runtime_error);
    CHECK_THROWS_AS(CoreMlSession(compiled, inputs, {}), std::runtime_error);

    const LogText log;
    const auto left = pfld(true), right = pfld(true);
    const auto differing = [&](OnnxSession& session) {
        int count = 0;
        for (int i = 0; i < 100; ++i) count += landmarks(session) != expected;
        return count;
    };
    auto of_left = std::async(std::launch::async, [&] { return differing(*left); });
    CHECK(differing(*right) == 0);
    CHECK(of_left.get() == 0);
    CHECK(log.has(kDirect));
}

TEST_CASE("a model that fails on Core ML without ONNX Runtime goes on with the CPU, then with ONNX Runtime") {
    const FilledHome home;
    const std::vector<float> expected = landmarks(*pfld(true));
    if (fs::file_size(cached(home, "ready").at(0)) == 0) return;  // no Neural Engine here
    const LogText log;
    const auto session = pfld(true);
    const std::vector<float> small(56 * 56);
    std::vector<Tensor> outputs;
    CHECK_THROWS_AS(session->run({TensorType::Float32, small.data(), {1, 1, 56, 56}}, outputs), std::runtime_error);
    check_near(landmarks(*session), expected, 0.01);
    const auto proven = [&] {
        const auto ready = cached(home, "ready");
        return !ready.empty() && fs::file_size(ready[0]) > 0;
    };
    // Without a Neural Engine the CPU can win this time
    const auto decided = [&] { return proven() || log.has(kSlower); };
    for (const double end = now_s() + 20; !decided() && now_s() < end;) sleep_s(0.01);
    CHECK(decided());
    check_near(landmarks(*session), expected, 0.01);
}

TEST_CASE("a cached Core ML model that broke since is made again") {
    const FilledHome home;
    const std::vector<float> expected = landmarks(*pfld(true));
    const auto the = [&](std::string_view name) {
        const auto found = cached(home, name);
        REQUIRE(found.size() == 1);
        return found[0];
    };
    if (fs::file_size(the("ready")) == 0) return;  // no Neural Engine here
    const auto breaks = [&](std::string_view what, const std::function<void()>& damage) {
        INFO(what);
        damage();
        const LogText log;
        CHECK(landmarks(*pfld(true)) == expected);
        CHECK_FALSE(log.has(kDirect));
        CHECK(log.has(kCompared));
    };
    breaks("other weights", [&] {
        const fs::path weights = the("model.espresso.weights");
        std::string numbers = paths::read_file(weights);
        std::fill(numbers.begin() + static_cast<std::ptrdiff_t>(numbers.size() / 2), numbers.end(), '\0');
        paths::atomic_write(weights, numbers);
    });
    breaks("no model", [&] { fs::remove_all(the("model.espresso.weights").parent_path()); });
    breaks("other outputs", [&] {
        const fs::path ready = the("ready");
        nlohmann::json proof = nlohmann::json::parse(paths::read_file(ready));
        proof["outputs"].push_back(proof["outputs"][0]);
        paths::atomic_write(ready, proof.dump(1));
    });
    {
        const LogText log;
        CHECK(landmarks(*pfld(true)) == expected);
        CHECK(log.has(kDirect));
    }
    breaks("every file", [&] {
        std::vector<fs::path> files;
        for (const auto& entry : fs::recursive_directory_iterator(home.path / "Library/Caches/EyeTrackVR/Core ML")) {
            if (entry.is_regular_file() && entry.file_size() > 0) files.push_back(entry.path());
        }
        REQUIRE(files.size() > 1);
        for (const fs::path& file : files) std::ofstream(file, std::ios::trunc) << "damaged";
    });
}

TEST_CASE("Core ML works without a cache, and the app hears of the copies that makes") {
    const HomeDir home;
    const std::vector<float> expected = landmarks(*pfld(false));
    fs::create_directories(home.path / "Library");
    std::ofstream(home.path / "Library/Caches") << "no folder";
    check_near(landmarks(*pfld(true)), expected, 0.01);
    CHECK(leaves_model_copies());
}
