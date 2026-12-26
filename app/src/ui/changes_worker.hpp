// Hands configuration changes to something slow on a thread of its own, so that the thread that made them goes on
#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/config.hpp"

namespace etvr {

class ChangesWorker {
public:
    using Work = std::function<void(const Json& changes)>;

    // work gets what was added since its last call as one change, the newest value of each setting. It may block and throw
    ChangesWorker(const char* name, Work work);
    ~ChangesWorker();  // stop()
    ChangesWorker(const ChangesWorker&) = delete;
    ChangesWorker& operator=(const ChangesWorker&) = delete;

    void add(const Json& changes);  // any thread, returns at once
    // Waits for the call that runs now; what was not handed over yet is dropped, and so is what is added later
    void stop();

private:
    void run();

    const char* const name_;
    const Work work_;
    std::mutex mutex_;
    std::condition_variable wake_;
    Json pending_ = Json::object();
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace etvr
