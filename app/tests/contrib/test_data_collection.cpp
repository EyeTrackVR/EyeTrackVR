// Recordings against whole sessions of the Python app (tests/golden/contrib_data_collection.py), and what is left on disk
#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <opencv2/videoio.hpp>

#include "contrib/capture_files.hpp"
#include "contrib/collection_passes.hpp"
#include "contrib/collection_run.hpp"
#include "contrib/data_collection.hpp"
#include "contrib/session_recorder.hpp"
#include "core/i18n.hpp"
#include "core/ui_thread.hpp"
#include "doctest.h"
#include "platform/tts.hpp"
#include "platform/zip.hpp"
#include "support.hpp"
#include "temp_home.hpp"

using namespace etvr;
using namespace etvr::contrib;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Time that only waiting moves on
struct Clock {
    CollectionTools tools() {
        CollectionTools made;
        made.now = [this] { return now.load(); };
        made.sleep = [this](double seconds) { pass(seconds); };
        return made;
    }
    void pass(double seconds) {
        now = now + seconds;
        std::this_thread::yield();
    }
    std::atomic<double> now{0.0};
};

const json& golden() {
    static const json data = golden_json("contrib/data_collection.json");
    return data;
}

struct Events {
    void add(json event) {
        std::lock_guard lock(mutex);
        list.push_back(std::move(event));
    }
    std::mutex mutex;
    json list = json::array();
};

cv::Mat flat(int size, int64_t number) { return cv::Mat(size, size, CV_8UC3, cv::Scalar::all(static_cast<double>(number % 256))); }

double round_to_3(double value) { return std::round(value * 1000.0) / 1000.0; }

// Answers the app's commands at once. An old one knows neither the pinned dot nor the lights, and loses its fifth dot
class ScriptedOverlay final : public Overlay {
public:
    ScriptedOverlay(Events& events, Clock& clock, bool old) : events_(events), clock_(clock), old_(old) { signals_.push_latest(kSigReady); }

    int32_t recv(const KeepGoing&) override { throw OverlayTimeout("not used"); }
    std::optional<int32_t> try_recv(double timeout_s) override {
        auto signal = signals_.try_pop();
        if (!signal) clock_.pass(timeout_s);
        return signal;
    }
    void pause(double, const KeepGoing&) override {}
    void send(int32_t code, std::initializer_list<float> values) override {
        json event = {"send", code};
        for (const float value : values) event.push_back(round_to_3(value));
        events_.add(std::move(event));
        if (code >= 100 && code <= 106)
            for (const int answer : {0, 1, 2, 3, 4, 5, 6, 7, 8, 10}) signals_.push_latest(answer);
        else if (code == 111 && !(++dots_ == 5 && old_)) signals_.push_latest(20);
        else if (code == 113 && !old_) signals_.push_latest(21);
        else if ((code == 130 || code == 131) && !old_) signals_.push_latest(22);
        else if (code == 119 || code == 121) signals_.push_latest(19);
    }
    void send_text(int32_t, const std::string& text) override { events_.add({"text", text}); }
    std::optional<int> exit_code() override { return std::nullopt; }
    bool signalled() const override { return true; }
    std::string log_text() const override {
        return "[INFO] Gaze range: centre=(0, 0) m (0° elev)  ±1.47621 m (±26.2°) x +0.803848/-2.5173 m "
               "(15°..-40° elev)  coverage=0.7  cap=30° lat/15° up/40° down  lens-polygons=yes  ellipse-scale=1\n";
    }
    void finish() override {}
    void close() override {}

private:
    Events& events_;
    Clock& clock_;
    const bool old_;
    int dots_ = 0;
    BoundedQueue<int32_t> signals_{100};
};

// Both eyes' cameras: a new picture every 2 ms
class Feed {
public:
    explicit Feed(std::vector<std::shared_ptr<FrameQueue>> queues) {
        const auto push = [queues = std::move(queues)](int64_t number) {
            for (const auto& queue : queues) queue->push_latest({flat(64, number), number, 90.0, now_s()});
        };
        push(1);
        thread_ = std::thread([this, push] {
            for (int64_t number = 2; !stop_.wait_for(0.002); ++number) push(number);
        });
    }
    ~Feed() {
        stop_.set();
        thread_.join();
    }

private:
    Event stop_;
    std::thread thread_;
};

struct SpeechHook {
    explicit SpeechHook(std::function<void(const std::string&)> spoken) {
        tts::set_speech_hook(
            [spoken = std::move(spoken)](const std::string& text, const std::string&, const std::string&) { spoken(text); });
    }
    ~SpeechHook() { tts::set_speech_hook({}); }
};

std::vector<std::string> names_in(const fs::path& folder) {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(folder)) names.push_back(paths::to_utf8(entry.path().filename()));
    std::sort(names.begin(), names.end());
    return names;
}

void write(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// An empty capture folder
fs::path clean_captures() {
    temp_user_data();
    for (const auto& entry : fs::directory_iterator(capture_dir())) fs::remove_all(entry.path());
    return capture_dir();
}

// Runs what is posted to the UI until done() is true
bool drain_until(const std::function<bool()>& done, double timeout_s = 10.0) {
    for (const double end = now_s() + timeout_s; now_s() < end; sleep_s(0.002)) {
        ui_thread::drain();
        if (done()) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("the dots are where Python's random puts them") {
    const int counts[] = {20, 22, 4, 4};
    for (const auto& [seed, grids] : golden()["grids"].items()) {
        for (int pass = 0; pass < 4; ++pass) {
            json dots = json::array();
            for (const DotPosition& dot : jittered_grid_positions(seed, pass, counts[pass])) dots.push_back({dot.x, dot.y});
            CHECK(dots == grids[pass]);
        }
        json dots = json::array();
        for (const DotPosition& dot : blinkdot_positions(seed)) dots.push_back({dot.x, dot.y});
        CHECK(dots == golden()["blinkdots"][seed]);
    }
    CHECK(dot_label("gaze", {0.0, -0.5}) == "gaze_x+0.000_y-0.500");
}

TEST_CASE("a whole recording says, sends and writes what the Python app's does") {
    i18n::init("en");
    for (const char* kind : {"none", "current", "old"}) {
        CAPTURE(kind);
        const json& expected = golden()["sessions"][kind];
        const fs::path captures = clean_captures();
        ConfigStore store(temp_user_data());
        store.edit([](Config& config) {
            config.right_eye.rotation_angle = -90;
            config.left_eye.rotation_angle = 12;
        });

        Events events;
        const SpeechHook speech([&](const std::string& text) { events.add({"say", text}); });
        const std::vector<CollectionRun::Eye> eyes = {{EyeId::Right, std::make_shared<FrameQueue>(10)},
                                                      {EyeId::Left, std::make_shared<FrameQueue>(10)}};
        const Feed feed({eyes[0].frames, eyes[1].frames});
        fs::path zip_file;
        CollectionRun::Events listener;
        listener.status = [&](const std::string& text) {
            const std::string folder = paths::to_utf8(captures / "");
            const size_t at = text.find(folder);
            events.add({"status", at == std::string::npos ? text : text.substr(0, at) + text.substr(at + folder.size())});
        };
        listener.progress = [&](int current, int total) { events.add({"progress", current, total}); };
        listener.ready = [&](const fs::path& zip) { zip_file = zip; };
        Clock clock;
        CollectionTools tools = clock.tools();
        tools.seed = [] { return "aB3dE5gH1"; };
        tools.launch = [&](const std::vector<std::string>& args, double) {
            json event = {"launch"};
            for (const std::string& arg : args) event.push_back(arg);
            events.add(std::move(event));
            return std::make_unique<ScriptedOverlay>(events, clock, std::string_view(kind) == "old");
        };
        Event cancel;
        CollectionRun(store, eyes, std::string_view(kind) != "none", cancel, listener, tools).run();

        CHECK_FALSE(cancel.is_set());
        REQUIRE(events.list.size() == expected["events"].size());
        for (size_t i = 0; i < events.list.size(); ++i) CHECK(events.list[i] == expected["events"][i]);

        REQUIRE(zip_file.filename() == expected["zip"].get<std::string>());
        CHECK(names_in(captures) == std::vector<std::string>{expected["zip"].get<std::string>()});
        zip::Reader reader(zip_file);
        std::vector<std::string> names;
        int videos = 0;
        for (const zip::Entry& entry : reader.entries()) {
            std::string content;
            if (entry.name.find("_full_session_") != std::string::npos) {
                ++videos;
                const fs::path copy = temp_user_data() / paths::from_utf8(entry.name).filename();
                {
                    std::ofstream file(copy, std::ios::binary);
                    reader.read(entry, [&](std::string_view block) { file << block; });
                }
                cv::VideoCapture video(paths::to_utf8(copy));
                CHECK(video.get(cv::CAP_PROP_FPS) == doctest::Approx(90.0));
                CHECK(video.get(cv::CAP_PROP_FRAME_COUNT) > static_cast<double>(expected["labels"].size()));
                video.release();
                fs::remove(copy);
                continue;
            }
            names.push_back(entry.name);
            reader.read(entry, [&](std::string_view block) { content += block; });
            if (entry.name.find("capture_manifest.json") != std::string::npos) CHECK(json::parse(content) == expected["manifest"]);
            if (entry.name.find("_timestamps.txt") == std::string::npos) continue;
            // "<frame number> #<label>#", each snapshot newer than the one before
            json labels = json::array();
            std::istringstream lines(content);
            int64_t last = 0;
            for (std::string line; std::getline(lines, line);) {
                if (!line.empty() && line.back() == '\r') line.pop_back();  // Windows, as Python writes it there
                if (line.empty() || line[0] == '#') continue;
                const int64_t number = std::stoll(line);
                CHECK(number > last);
                last = number;
                labels.push_back(line.substr(line.find(' ') + 1));
            }
            CHECK(labels == expected["labels"]);
        }
        std::sort(names.begin(), names.end());
        CHECK(json(names) == expected["files"]);
        CHECK(videos == 2);
    }
}

TEST_CASE("a recording that fails or gets no frames leaves nothing behind") {
    i18n::init("en");
    const fs::path captures = clean_captures();
    write(captures / "v6_other_ETVR_Output/keep.txt", "x");
    write(captures / "v6_other_ETVR_User_Data_Output.zip", "zip");
    const auto before = names_in(captures);
    ConfigStore store(temp_user_data());
    Event cancel;
    std::vector<std::string> said;
    const SpeechHook silent([](const std::string&) {});
    CollectionRun::Events listener;
    listener.status = [&](const std::string& text) { said.push_back(text); };
    listener.progress = [](int, int) {};
    listener.ready = [](const fs::path&) { FAIL_CHECK("no ZIP expected"); };
    Clock clock;
    CollectionTools tools = clock.tools();
    const std::vector<CollectionRun::Eye> eyes = {{EyeId::Left, std::make_shared<FrameQueue>(10)}};
    SUBCASE("a camera without frames") {
        CollectionRun(store, eyes, false, cancel, listener, tools).run();
        CHECK(said == std::vector<std::string>{tr("data_collection.status_no_frames")});
    }
    SUBCASE("an error during a prompt") {
        const Feed feed({eyes[0].frames});
        listener.progress = [](int, int) { throw std::runtime_error("exploded"); };
        CollectionRun(store, eyes, false, cancel, listener, tools).run();
        CHECK(cancel.is_set());
        CHECK(said[1] == tr("data_collection.status_error", {{"error", "exploded"}}));
        CHECK(said.back() == tr("data_collection.status_cancelled"));
    }
    SUBCASE("labels that can't be written") {
        const Feed feed({eyes[0].frames});
        tools.seed = [] { return "aB3dE5gH1"; };
        const fs::path labels = captures / "v6_aB3dE5gH1_ETVR_Output/v6_aB3dE5gH1_Left_timestamps.txt";
        int prompts = 0;
        listener.progress = [&](int, int) {
            if (++prompts == 2 && fs::remove(labels)) fs::create_directory(labels);
        };
        CollectionRun(store, eyes, false, cancel, listener, tools).run();
        CHECK(prompts == 2);
        CHECK(said.back() == tr("data_collection.status_cancelled"));
    }
    CHECK(names_in(captures) == before);
}

TEST_CASE("DataCollection records the running cameras and lets go of them") {
    i18n::init("en");
    const fs::path captures = clean_captures();
    ConfigStore store(temp_user_data());
    Camera right(store, EyeId::Right, std::make_shared<FrameQueue>(2)), left(store, EyeId::Left, std::make_shared<FrameQueue>(2));
    std::vector<RecordedEye> running;
    auto collection = std::make_unique<DataCollection>(store, [&] { return running; });
    std::vector<std::string> said;
    std::optional<std::optional<fs::path>> finished;
    CaptureListener listener;
    listener.status = [&](const std::string& text) { said.push_back(text); };
    listener.finished = [&](std::optional<fs::path> zip) { finished = zip; };

    CHECK_FALSE(collection->start(false, listener));
    CHECK(said == std::vector<std::string>{tr("data_collection.status_no_cameras")});

    // Only the left eye runs; the user stops during the first prompt
    running = {{EyeId::Left, &left}};
    const SpeechHook speech([&](const std::string&) { ui_thread::post([&] { collection->stop(); }); });
    REQUIRE(collection->start(false, listener));
    CHECK(collection->running());
    CHECK_FALSE(collection->start(false, listener));
    REQUIRE(left.extra_outputs().size() == 1);
    CHECK(right.extra_outputs().empty());
    {
        const Feed feed(left.extra_outputs());
        REQUIRE(drain_until([&] { return finished.has_value(); }));
    }
    CHECK_FALSE(finished->has_value());
    CHECK_FALSE(collection->running());
    CHECK(left.extra_outputs().empty());
    CHECK(said.back() == tr("data_collection.status_cancelled"));
    CHECK(names_in(captures).empty());

    // Destroyed while waiting for frames: no call follows
    finished.reset();
    REQUIRE(collection->start(false, listener));
    const size_t calls = said.size();
    collection.reset();
    ui_thread::drain();
    CHECK((!finished && said.size() == calls));
    CHECK(left.extra_outputs().empty());
    CHECK(names_in(captures).empty());
}

TEST_CASE("DataCollection hands a finished recording on, unless the user stopped it before the end") {
    i18n::init("en");
    const fs::path captures = clean_captures();
    ConfigStore store(temp_user_data());
    Camera camera(store, EyeId::Right, std::make_shared<FrameQueue>(2));
    CollectionTools tools;
    tools.now = [] { return now_s() * 400.0; };
    tools.sleep = [](double seconds) { sleep_s(seconds / 400.0); };
    DataCollection collection(store, [&] { return std::vector<RecordedEye>{{EyeId::Right, &camera}}; }, tools);
    bool stop_at_end = false;
    SUBCASE("to the end") {}
    SUBCASE("stopped while the last words are spoken") { stop_at_end = true; }
    const SpeechHook speech([&](const std::string& text) {
        if (stop_at_end && text == prompt_text("done")) ui_thread::post([&] { collection.stop(); });
    });
    std::optional<std::optional<fs::path>> finished;
    CaptureListener listener;
    listener.finished = [&](std::optional<fs::path> zip) { finished = zip; };
    REQUIRE(collection.start(false, listener));
    {
        const Feed feed(camera.extra_outputs());
        REQUIRE(drain_until([&] { return finished.has_value(); }));
    }
    if (stop_at_end) {
        CHECK_FALSE(finished->has_value());
    } else {
        REQUIRE(finished->has_value());
        CHECK(names_in(captures) == std::vector<std::string>{paths::to_utf8((*finished)->filename())});
        collection.discard(**finished);
    }
    CHECK(names_in(captures).empty());
}

TEST_CASE("the recorder writes every frame, and a snapshot is newer than its request") {
    const auto frame = [](int64_t number) { return CameraFrame{flat(4, number), number, 90.0, 0.0}; };
    const auto queue = std::make_shared<FrameQueue>(10);
    std::vector<int> written;
    std::atomic<size_t> count{0};
    SessionRecorder recorder({queue}, [](size_t, const cv::Mat& image) { return image; },
                             [&](size_t, const cv::Mat& image) {
                                 written.push_back(image.at<cv::Vec3b>(0, 0)[0]);
                                 ++count;
                             });
    recorder.start();
    for (int64_t i = 0; i < 45; ++i) {
        while (queue->size() == 10) sleep_s(0.001);
        queue->push_latest(frame(i));
    }
    while (count < 45) sleep_s(0.001);
    CHECK_FALSE(recorder.next_frame(0, 0.02));

    std::optional<SessionRecorder::Snapshot> snapshot;
    std::atomic<bool> got{false};
    std::thread waiter([&] {
        snapshot = recorder.next_frame(0, 5.0);
        got = true;
    });
    int64_t number = 100;
    for (; !got; sleep_s(0.002)) queue->push_latest(frame(number++));
    waiter.join();
    REQUIRE(snapshot);
    CHECK(snapshot->number >= 100);
    CHECK(snapshot->image.at<cv::Vec3b>(0, 0)[0] == snapshot->number % 256);
    queue->push_latest(frame(7));
    recorder.stop();
    CHECK(written.back() == 7);
    CHECK_FALSE(recorder.next_frame(0, 5.0));
    for (int i = 0; i < 45; ++i) CHECK(written[i] == i);
}

TEST_CASE("each eye gets its half of a Bigscreen frame, without alpha") {
    cv::Mat frame(2, 6, CV_8UC4, cv::Scalar(1, 2, 3, 4));
    frame.colRange(3, 6).setTo(cv::Scalar(5, 6, 7, 8));
    const cv::Mat left = eye_image(frame, EyeId::Left, true), right = eye_image(frame, EyeId::Right, true);
    CHECK((left.size() == cv::Size(3, 2) && left.type() == CV_8UC3 && left.at<cv::Vec3b>(1, 2) == cv::Vec3b(1, 2, 3)));
    CHECK((right.size() == cv::Size(3, 2) && right.at<cv::Vec3b>(0, 0) == cv::Vec3b(5, 6, 7)));
    CHECK(eye_image(frame, EyeId::Left, false).cols == 6);
}

TEST_CASE("only the app's own recordings are deleted") {
    const fs::path captures = clean_captures();
#ifndef _WIN32
    CHECK((fs::status(captures).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
#endif
    write(captures / "v6_1_ETVR_Output/LEFT.avi", "video");
    write(captures / "v6_1_ETVR_Output/snapshots/center.png", "png");
    const fs::path ours = zip_output("1", captures / "v6_1_ETVR_Output");
    CHECK(ours == captures / "v6_1_ETVR_User_Data_Output.zip");
    std::set<std::string> members;
    {
        zip::Reader reader(ours);
        for (const zip::Entry& entry : reader.entries()) members.insert(entry.name);
    }
    CHECK(members == std::set<std::string>{"v6_1_ETVR_Output/LEFT.avi", "v6_1_ETVR_Output/snapshots/center.png"});

    const fs::path copy = temp_user_data() / "v6_2_ETVR_User_Data_Output.zip", other = captures / "notes.zip";
    write(copy, "zip");
    write(other, "zip");
    for (const fs::path& path : {ours, copy, other, fs::path(), ours}) discard_capture(path);
    CHECK_FALSE(fs::exists(ours));
    CHECK((fs::exists(copy) && fs::exists(other)));

    // What an earlier run left goes, with its working folder
    write(captures / "v6_3_ETVR_User_Data_Output.zip", "zip");
    sweep_captures();
    CHECK(names_in(captures) == std::vector<std::string>{"notes.zip"});
}

TEST_CASE("ARM64 never tries H.264, and some codec works here") {
    CHECK(video_codecs(false, true) == std::vector<VideoCodec>{{"XVID", "avi"}, {"MJPG", "avi"}});
    CHECK(video_codecs(false, false).front() == VideoCodec{"avc1", "mp4"});
    const fs::path captures = clean_captures();
    CHECK(find_video_codec().fourcc.size() == 4);
    CHECK(names_in(captures).empty());
    CHECK_FALSE(overlay_gaze_range("[INFO] Done\n"));
}
