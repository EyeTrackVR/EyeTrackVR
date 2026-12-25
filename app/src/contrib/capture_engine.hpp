// What the contribution flow needs of the recorder. DataCollection is the real one
#pragma once
#include <functional>
#include <optional>
#include <string>

#include "core/paths.hpp"

namespace etvr::contrib {

// Called on the UI thread
struct CaptureListener {
    std::function<void(const std::string& text)> status;        // translated, for the user
    std::function<void(int current, int total)> progress;       // a prompt or pass starts; current counts from 1
    std::function<void(std::optional<paths::fs::path> zip)> finished;  // last call. nullopt: stopped or failed, nothing kept
};

// UI thread only. No call blocks for long
class CaptureEngine {
public:
    virtual ~CaptureEngine() = default;
    // Once, before the first recording: removes what an earlier run left behind
    virtual void prepare() = 0;
    // Starts recording every running camera. False when there is none, after listener.status said so, or while one is running.
    // Else listener.finished follows, never from inside this call
    virtual bool start(bool use_overlay, CaptureListener listener) = 0;
    // Ends the recording early without a result; finished(nullopt) follows some moments later
    virtual void stop() = 0;
    virtual bool running() const = 0;  // from start() until finished
    // Deletes a recording it made. Leaves any other file alone
    virtual void discard(const paths::fs::path& zip) = 0;
};

}  // namespace etvr::contrib
