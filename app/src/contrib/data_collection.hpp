// Records the eye cameras through a guided session and packs it as a ZIP in capture_dir()
// (the engine of data_collection.py and data_collection_passes.py)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "camera/camera.hpp"
#include "contrib/capture_engine.hpp"
#include "contrib/collection_run.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr::contrib {

// A running eye. camera is the one that delivers its frames: with a shared source both eyes name the same camera
struct RecordedEye {
    EyeId eye;       // Left or Right
    Camera* camera;  // must outlive the DataCollection
};

// The recording runs on a worker thread, the video on the recorder's. Prompts are spoken through tts::speak.
// On a Steam Frame tracking pauses meanwhile (models_paused_for_recording). Made, used and destroyed on the UI thread
class DataCollection final : public CaptureEngine {
public:
    // Called in start(), on the UI thread: the eyes to record, in the order right, left
    using RunningEyes = std::function<std::vector<RecordedEye>()>;

    // Touches no file. The store must outlive this
    DataCollection(const ConfigStore& store, RunningEyes running_eyes, CollectionTools tools = {});
    // Stops a recording and waits for it, up to some seconds while the overlay closes. No listener call follows
    ~DataCollection() override;

    void prepare() override;
    bool start(bool use_overlay, CaptureListener listener) override;
    void stop() override;
    bool running() const override;
    void discard(const paths::fs::path& zip) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::contrib
