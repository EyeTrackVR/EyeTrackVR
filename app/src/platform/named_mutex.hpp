// A Windows named mutex, held only so that other programs can see EyeTrackVR publishes (foveation_gaze_sender._NamedMutex)
#pragma once
#include <optional>
#include <string>
#include <utility>

namespace etvr {

class NamedMutex {
public:
    explicit NamedMutex(std::string name) : name_(std::move(name)) {}  // "Local\\eyetrackvr-osc-gaze"
    ~NamedMutex() { release(); }
    NamedMutex(const NamedMutex&) = delete;
    NamedMutex& operator=(const NamedMutex&) = delete;

    // Makes the mutex exist until release(). False off Windows; false and a warning in the log when Windows refuses
    bool acquire();
    void release();
    bool held() const { return handle_ != nullptr; }

    // Whether some program holds one with this name; never makes it. nullopt off Windows
    static std::optional<bool> exists(const std::string& name);

private:
    std::string name_;
    void* handle_ = nullptr;
};

}  // namespace etvr
