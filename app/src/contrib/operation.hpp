// The one background operation of a contribution page: its thread, how it ends, and its way back to the UI thread
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "contrib/client.hpp"
#include "core/sync.hpp"

namespace etvr::contrib {

// UI thread, but for what is said to be the worker's
class Operation {
public:
    // Language keys of the texts for a lost connection and for a failure that has no text of its own
    Operation(const char* connection_error, const char* other_error);
    ~Operation() { stop(); }
    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;

    // Runs work on a thread of its own, after waiting for the one before. Then done("") or, when work threw, done(why) runs on
    // the UI thread
    void start(std::function<void()> work, std::function<void(const std::string& error)> done);
    // Makes work that watches cancel() end soon, with Paused
    void pause() { cancel_.set(); }
    // Ends work that watches either event, and waits for it. Nothing posted runs any more. For the owner's destructor
    void stop();

    const Event& cancel() const { return cancel_; }
    // Set by stop() only. For work that a closed page lets finish
    const Event& stopping() const { return stopping_; }
    // Runs work on the UI thread, unless this object is gone by then. Any thread
    void post(std::function<void()> work, double delay_s = 0) const;
    // A client's progress, passed on to the UI thread at most ten times a second. For the worker
    ProgressCallback progress(std::function<void(const std::string& text, int64_t done, int64_t total)> show) const;

private:
    const char* const connection_error_;
    const char* const other_error_;
    Event cancel_, stopping_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::weak_ptr<bool> alive_ref_ = alive_;  // for the worker: alive_ itself changes in stop()
    std::thread thread_;
};

// round(100 * done / total), as Python rounds
int percent_of(int64_t done, int64_t total);
// A size in MiB with one digit
std::string mib_text(int64_t bytes);

}  // namespace etvr::contrib
