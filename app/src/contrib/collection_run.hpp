// One guided recording from the first frame to the ZIP: DataCollection's worker thread (data_collection._run_collection and the
// passes of data_collection_passes.py)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/videoio.hpp>

#include "calibration/overlay_launch.hpp"
#include "camera/camera.hpp"
#include "contrib/collection_passes.hpp"
#include "contrib/session_recorder.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"
#include "core/paths.hpp"
#include "core/sync.hpp"

namespace etvr::contrib {

// Nine random letters and digits, for the file names
std::string new_session_seed();

// What a recording uses from outside itself, so tests can run one on a scripted overlay and a fast clock
struct CollectionTools {
    OverlayLauncher launch = launch_overlay;
    std::function<double()> now = now_s;
    std::function<void(double seconds)> sleep = sleep_s;
    std::function<std::string()> seed = new_session_seed;
};

class CollectionRun {
public:
    static constexpr size_t kQueueFrames = 10;
    static constexpr double kFrameTimeoutS = 5.0;  // for one snapshot

    struct Eye {
        EyeId id;                            // Left or Right
        std::shared_ptr<FrameQueue> frames;  // attached to its camera already
    };
    // Called on the thread of run()
    struct Events {
        std::function<void(const std::string& text)> status;
        std::function<void(int current, int total)> progress;
        std::function<void(const paths::fs::path& zip)> ready;  // packed. The run still says "you are done" after it
    };

    // cancel ends the run early. It is set by the run itself when that fails. Both references must outlive this
    CollectionRun(const ConfigStore& store, std::vector<Eye> eyes, bool use_overlay, Event& cancel, Events events,
                  CollectionTools tools = {});

    // Blocks for the whole recording. Never throws; leaves only the ZIP, and that only when it was not cancelled before
    void run();

private:
    void record();
    std::vector<CameraFrame> first_frames();  // empty: stopped, or a camera gave none
    void open_videos(const std::vector<CameraFrame>& first);
    void write_video(size_t eye, const cv::Mat& frame);
    cv::Mat prepare(size_t eye, const cv::Mat& frame) const;
    void pack();

    void start_overlay();
    void close_overlay();
    void run_prompts();

    // collection_run_passes.cpp
    void run_overlay_passes();
    void run_overlay_pass(int number, const OverlayPass& pass);
    void run_headset_shift_pass();
    void run_dilation_reference_pass();
    void run_blinkdot_pass();
    void run_blink_pass_no_overlay();
    void run_closed_roam_pass();

    bool cancelled() const { return cancel_.is_set(); }
    void status(std::string_view key) const;
    // False when stopped meanwhile
    bool wait_speech(const Event& done) const;
    bool hold(double seconds) const;
    bool wait_signal(int32_t signal, double timeout_s) const;
    void drop_signals() const;  // sent before now
    // A snapshot of each eye: a line in its timestamps file and a picture, numbered index_, which then counts up
    void capture(const std::string& label, const std::string& file_label, const paths::fs::path& folder);
    void capture(const std::string& label) { capture(label, label, output_dir_); }
    void burst(const std::string& label, int frames, const paths::fs::path& folder);  // about 0.2 s apart

    const ConfigStore& store_;
    const std::vector<Eye> eyes_;
    Event& cancel_;
    const Events events_;
    const CollectionTools tools_;

    std::string seed_;
    paths::fs::path output_dir_;  // the working folder, "" before it was made
    std::vector<paths::fs::path> timestamp_files_;
    std::vector<cv::VideoWriter> videos_;
    std::vector<cv::Size> video_sizes_;
    std::unique_ptr<SessionRecorder> recorder_;  // writes to the videos: destroyed before them
    std::unique_ptr<Overlay> overlay_;
    bool use_overlay_;
    int index_ = 1;
};

}  // namespace etvr::contrib
