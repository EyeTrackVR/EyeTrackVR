#include "ui/changes_worker.hpp"

#include <utility>

#include "core/log.hpp"

namespace etvr {

namespace {
const log::Logger logger("app");
}

ChangesWorker::ChangesWorker(const char* name, Work work) : name_(name), work_(std::move(work)), thread_([this] { run(); }) {}

ChangesWorker::~ChangesWorker() { stop(); }

void ChangesWorker::add(const Json& changes) {
    {
        const std::lock_guard lock(mutex_);
        if (stopping_) return;
        pending_.update(changes);
    }
    wake_.notify_one();
}

void ChangesWorker::stop() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
}

void ChangesWorker::run() {
    std::unique_lock lock(mutex_);
    while (true) {
        wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
        if (stopping_) return;
        const Json changes = std::exchange(pending_, Json::object());
        lock.unlock();
        try {
            work_(changes);
        } catch (const std::exception& e) {
            logger.error("{} could not follow the settings: {}", name_, e.what());
        }
        lock.lock();
    }
}

}  // namespace etvr
