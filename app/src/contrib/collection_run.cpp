#include "contrib/collection_run.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <exception>
#include <fstream>
#include <random>
#include <system_error>
#include <utility>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "contrib/capture_files.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"

namespace etvr::contrib {
namespace {

namespace fs = paths::fs;
const log::Logger logger("data_collection");

constexpr double kStepS = 0.01;     // how often a wait looks at the cancel event
constexpr double kReceiveS = 0.1;  // the same while waiting for the overlay

const char* eye_name(EyeId eye) { return eye == EyeId::Left ? "Left" : "Right"; }

std::string local_time() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                       local.tm_min, local.tm_sec);
}

// A session without its labels is worth nothing, so a failure ends it or the pass
void append_text(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::app);
    file << text;
    file.close();
    if (!file) throw fs::filesystem_error("Could not write", path, std::make_error_code(std::errc::io_error));
}

// Not cv::imwrite, which can't open every path on Windows
void write_png(const fs::path& path, const cv::Mat& image) {
    std::vector<uchar> data;
    bool ok = cv::imencode(".png", image, data);
    if (ok) {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        file.close();
        ok = !file.fail();
    }
    if (!ok) logger.warning("Could not write {}", paths::to_utf8(path));
}

}  // namespace

std::string new_session_seed() {
    static constexpr std::string_view kSymbols = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::random_device random;
    std::uniform_int_distribution<size_t> symbol(0, kSymbols.size() - 1);
    std::string seed;
    for (int i = 0; i < 9; ++i) seed += kSymbols[symbol(random)];
    return seed;
}

CollectionRun::CollectionRun(const ConfigStore& store, std::vector<Eye> eyes, bool use_overlay, Event& cancel, Events events,
                             CollectionTools tools)
    : store_(store),
      eyes_(std::move(eyes)),
      cancel_(cancel),
      events_(std::move(events)),
      tools_(std::move(tools)),
      use_overlay_(use_overlay) {}

void CollectionRun::run() {
    try {
        record();
    } catch (const std::exception& e) {
        logger.error("Capture could not finish: {}", e.what());
        cancel_.set();
        status("data_collection.status_recording_failed");
    }
    recorder_.reset();
    videos_.clear();
    std::error_code ec;
    if (!output_dir_.empty()) fs::remove_all(output_dir_, ec);
}

void CollectionRun::record() {
    // Another seed on a clash, never the folder of an earlier session
    const fs::path root = capture_dir();
    fs::path folder;
    do {
        seed_ = tools_.seed();
        folder = root / fmt::format("{}_{}{}", kDataCollectionVersion, seed_, kCaptureFolderSuffix);
    } while (!fs::create_directory(folder));
    output_dir_ = folder;

    // What the cameras are set up as is for the manifest only: the pictures stay raw
    const ConfigPtr config = store_.get();
    nlohmann::json manifest = {
        {"schema", "etvr-capture-v1"},
        {"image_coordinate_frame", "raw_camera"},
        {"eyes", nlohmann::json::array()},
        {"dilation_reference",
         {{"target_type", "illumination_phase_only"},
          {"backdrop_gray_8bit", {{"dim", 24}, {"bright", 208}}},
          {"adaptation_seconds", 3},
          {"frames_per_phase", 12}}},
    };
    for (const Eye& eye : eyes_)
        manifest["eyes"].push_back({{"eye", eye_name(eye.id)}, {"camera_rotation_degrees", config->eye(eye.id).rotation_angle}});
    write_manifest(output_dir_, manifest);

    for (const Eye& eye : eyes_) {
        timestamp_files_.push_back(output_dir_ / fmt::format("{}_{}_{}_timestamps.txt", kDataCollectionVersion, seed_, eye_name(eye.id)));
        append_text(timestamp_files_.back(),
                    fmt::format("# Format: <frame_number> <prompt_text>\n# Version: {}\n# Recorded on: {}\n# Seed: {}\n\n",
                                kDataCollectionVersion, local_time(), seed_));
    }

    const std::vector<CameraFrame> first = first_frames();
    if (cancelled()) return status("data_collection.status_cancelled");
    if (first.empty()) return status("data_collection.status_no_frames");
    open_videos(first);
    std::vector<std::shared_ptr<FrameQueue>> queues;
    for (const Eye& eye : eyes_) queues.push_back(eye.frames);
    recorder_ = std::make_unique<SessionRecorder>(
        std::move(queues), [this](size_t eye, const cv::Mat& frame) { return prepare(eye, frame); },
        [this](size_t eye, const cv::Mat& frame) { write_video(eye, frame); });
    recorder_->start();

    if (use_overlay_) start_overlay();
    try {
        run_prompts();
        if (use_overlay_ && !cancelled()) run_overlay_passes();
        if (use_overlay_ && !cancelled()) run_headset_shift_pass();
        if (use_overlay_ && !cancelled()) run_dilation_reference_pass();
        // Frames in the middle of a blink with a brow held still, so that blinks don't move the eyebrows
        if (!cancelled()) use_overlay_ ? run_blinkdot_pass() : run_blink_pass_no_overlay();
        // Closed lids under a moving face
        if (!cancelled()) run_closed_roam_pass();
    } catch (const std::exception& e) {
        cancel_.set();
        logger.error("Data collection aborted by an unexpected error: {}", e.what());
        events_.status(tr("data_collection.status_error", {{"error", e.what()}}));
    }
    close_overlay();
    recorder_->stop();
    for (cv::VideoWriter& video : videos_) video.release();
    if (cancelled()) return status("data_collection.status_cancelled");

    if (use_overlay_) {
        // After the overlay has closed, so its log is complete
        try {
            if (auto range = overlay_gaze_range(overlay_->log_text())) {
                manifest["gaze_range_degrees"] = std::move(*range);
                write_manifest(output_dir_, manifest);
            } else {
                logger.warning("The overlay did not report where it drew the dots.");
            }
        } catch (const std::exception& e) {
            logger.error("Could not record the overlay's dot range: {}", e.what());
        }
    }
    pack();
}

void CollectionRun::pack() {
    const fs::path zip = zip_output(seed_, output_dir_);
    events_.ready(zip);
    // The ZIP is beside the folder, so this drops the working copy only
    std::error_code ec;
    fs::remove_all(output_dir_, ec);
    if (wait_speech(*say("done"))) events_.status(tr("data_collection.status_done", {{"path", paths::to_utf8(zip)}}));
    else status("data_collection.status_cancelled");
}

// ---- Pictures

std::vector<CameraFrame> CollectionRun::first_frames() {
    std::vector<CameraFrame> frames(eyes_.size());
    size_t missing = eyes_.size();
    const double deadline = tools_.now() + 10.0;
    while (!cancelled()) {
        for (size_t eye = 0; eye < eyes_.size(); ++eye) {
            if (!frames[eye].image.empty()) continue;
            auto frame = eyes_[eye].frames->try_pop();
            if (!frame || frame->image.empty()) continue;
            frame->image = prepare(eye, frame->image);
            frames[eye] = std::move(*frame);
            --missing;
        }
        if (missing == 0) return frames;
        if (tools_.now() >= deadline) break;
        tools_.sleep(0.05);
    }
    return {};
}

cv::Mat CollectionRun::prepare(size_t eye, const cv::Mat& frame) const {
    return eye_image(frame, eyes_[eye].id, store_.get()->settings.gui_setup_mode == "bigscreen");
}

void CollectionRun::open_videos(const std::vector<CameraFrame>& first) {
    const VideoCodec codec = find_video_codec();
    const char* c = codec.fourcc.c_str();
    for (size_t eye = 0; eye < eyes_.size(); ++eye) {
        const cv::Mat& image = first[eye].image;
        const fs::path path = output_dir_ / fmt::format("{}_{}_full_session_{}.{}", kDataCollectionVersion, seed_,
                                                        eye_name(eyes_[eye].id), codec.container);
        // The camera's measured rate, else a fixed 60
        const double fps = first[eye].fps >= 10 && first[eye].fps <= 240 ? std::nearbyint(first[eye].fps) : 60.0;
        videos_.emplace_back(paths::to_utf8(path), cv::VideoWriter::fourcc(c[0], c[1], c[2], c[3]), fps, image.size(),
                             image.channels() == 3);
        video_sizes_.push_back(image.size());
    }
}

void CollectionRun::write_video(size_t eye, const cv::Mat& frame) {
    try {
        cv::Mat image = frame;
        if (frame.size() != video_sizes_[eye]) cv::resize(frame, image, video_sizes_[eye]);
        else if (!frame.isContinuous()) image = frame.clone();
        videos_[eye].write(image);
    } catch (const std::exception& e) {
        logger.error("Dropped a full-session video frame for eye index {}: {}", eye, e.what());
    }
}

void CollectionRun::capture(const std::string& label, const std::string& file_label, const fs::path& folder) {
    std::vector<std::optional<SessionRecorder::Snapshot>> snapshots(eyes_.size());
    for (size_t eye = 0; eye < eyes_.size(); ++eye) {
        // In slices, so that a dead camera doesn't hold up a stop
        const double deadline = now_s() + kFrameTimeoutS;
        while (!snapshots[eye] && !cancelled()) {
            const double left = deadline - now_s();
            if (left <= 0) break;
            snapshots[eye] = recorder_->next_frame(eye, std::min(left, 0.5));
        }
    }
    for (size_t eye = 0; eye < eyes_.size(); ++eye) {
        if (!snapshots[eye]) continue;
        append_text(timestamp_files_[eye], fmt::format("{} #{}#\n", snapshots[eye]->number, label));
    }
    for (size_t eye = 0; eye < eyes_.size(); ++eye) {
        if (!snapshots[eye]) continue;
        write_png(folder / fmt::format("{}_{}_{}_{:02}_{}.png", kDataCollectionVersion, seed_, eye_name(eyes_[eye].id), index_, file_label),
                  snapshots[eye]->image);
    }
    ++index_;
}

void CollectionRun::burst(const std::string& label, int frames, const fs::path& folder) {
    for (int i = 0; i < frames && !cancelled(); ++i) {
        tools_.sleep(0.18);
        capture(label, label, folder);
    }
}

// ---- Waiting

void CollectionRun::status(std::string_view key) const { events_.status(tr(key)); }

bool CollectionRun::wait_speech(const Event& done) const {
    while (!done.is_set()) {
        if (cancelled()) return false;
        tools_.sleep(kStepS);
    }
    return !cancelled();
}

bool CollectionRun::hold(double seconds) const {
    const double until = tools_.now() + seconds;
    while (tools_.now() < until) {
        if (cancelled()) return false;
        tools_.sleep(kStepS);
    }
    return !cancelled();
}

bool CollectionRun::wait_signal(int32_t signal, double timeout_s) const {
    const double deadline = tools_.now() + timeout_s;
    while (tools_.now() < deadline && !cancelled())
        if (overlay_->try_recv(kReceiveS) == signal) return true;
    return false;
}

void CollectionRun::drop_signals() const {
    while (overlay_->try_recv(0.0)) {
    }
}

// ---- The overlay

void CollectionRun::start_overlay() {
    use_overlay_ = false;
    try {
        // Wider than the overlay's own careful range
        overlay_ = tools_.launch({"interactive", "--coverage=0.80", "--max-deg=36", "--max-deg-up=20", "--max-deg-down=40"},
                                 kOverlayTimeoutS);
        status("data_collection.status_waiting_overlay");
        const double deadline = tools_.now() + 15.0;
        while (!use_overlay_ && tools_.now() < deadline && !cancelled()) {
            const auto signal = overlay_->try_recv(kReceiveS);
            if (signal == kSigReady) use_overlay_ = true;
            else if (!signal && overlay_->exit_code()) break;
        }
        status(use_overlay_ ? "data_collection.status_overlay_connected" : "data_collection.status_overlay_no_response");
    } catch (const OverlayMissing&) {
        status("data_collection.status_overlay_not_found");
    } catch (const std::exception& e) {
        events_.status(tr("data_collection.status_overlay_failed", {{"error", e.what()}}));
    }
}

void CollectionRun::close_overlay() {
    if (!overlay_) return;
    try {
        overlay_->send(kCmdQuit);
        overlay_->finish();
    } catch (const OverlayError& e) {
        logger.warning("Could not ask the overlay to quit: {}", e.what());
    }
    overlay_->close();
}

// ---- Spoken prompts, a snapshot after each

void CollectionRun::run_prompts() {
    std::vector<CollectionPrompt> prompts;
    for (const CollectionPrompt& prompt : collection_prompts())
        if (!(use_overlay_ && prompt.has_dot)) prompts.push_back(prompt);
    const int total = static_cast<int>(prompts.size());

    for (int i = 0; i < total && !cancelled(); ++i) {
        const CollectionPrompt& prompt = prompts[i];
        const std::string text = prompt_text(prompt.key);
        events_.status(tr("data_collection.status_speaking",
                          {{"text", text}, {"current", std::to_string(i + 1)}, {"total", std::to_string(total)}}));
        events_.progress(i + 1, total);
        if (use_overlay_) overlay_->send_text(kCmdText, text);
        if (!wait_speech(*say(prompt.key))) return;

        const auto now_spoken = say("now");
        if (!hold(2.0) || !wait_speech(*now_spoken)) return;
        status("data_collection.status_capturing");

        std::string name = prompt.label;
        for (char& c : name) c = c == ' ' ? '_' : c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
        capture(prompt.label, name, output_dir_);

        if (use_overlay_) overlay_->send(kCmdHideText);
        wait_speech(*say("captured"));
    }
}

}  // namespace etvr::contrib
