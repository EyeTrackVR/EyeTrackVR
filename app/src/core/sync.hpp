// Thread helpers: a settable event and a bounded queue (threading.Event, queue.Queue)
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace etvr {

class Event {
public:
    void set() {
        {
            std::lock_guard lock(mutex_);
            set_ = true;
            for (const Watch* watch : watches_) watch->on_set_();
        }
        cv_.notify_all();
    }
    void clear() {
        std::lock_guard lock(mutex_);
        set_ = false;
    }
    bool is_set() const {
        std::lock_guard lock(mutex_);
        return set_;
    }
    // True once set, false after the timeout
    bool wait_for(double seconds) const {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, std::chrono::duration<double>(seconds < 0 ? 0 : seconds), [this] { return set_; });
    }

    void wait() const {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return set_; });
    }

    // While it lives, on_set runs when the event is set, on that thread, or at once when it is set already: ends a wait for
    // something else, like a socket, without a timeout. on_set must be quick and leave the event alone. event may be null
    class Watch {
    public:
        Watch(const Event* event, std::function<void()> on_set) : event_(event), on_set_(std::move(on_set)) {
            if (!event_) return;
            std::lock_guard lock(event_->mutex_);
            event_->watches_.push_back(this);
            if (event_->set_) on_set_();
        }
        ~Watch() {
            if (!event_) return;
            std::lock_guard lock(event_->mutex_);
            event_->watches_.erase(std::find(event_->watches_.begin(), event_->watches_.end(), this));
        }
        Watch(const Watch&) = delete;
        Watch& operator=(const Watch&) = delete;

    private:
        friend class Event;
        const Event* const event_;
        const std::function<void()> on_set_;
    };

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    mutable std::vector<const Watch*> watches_;
    bool set_ = false;
};

template <class T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t max_size) : max_size_(max_size) {}

    // False when full
    bool try_push(T value) {
        {
            std::lock_guard lock(mutex_);
            if (items_.size() >= max_size_) return false;
            items_.push_back(std::move(value));
        }
        cv_.notify_one();
        return true;
    }
    // Drops the oldest item when full
    void push_latest(T value) {
        {
            std::lock_guard lock(mutex_);
            if (items_.size() >= max_size_) items_.pop_front();
            items_.push_back(std::move(value));
        }
        cv_.notify_one();
    }
    std::optional<T> try_pop() {
        std::lock_guard lock(mutex_);
        return take();
    }
    std::optional<T> pop_for(double seconds) {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, std::chrono::duration<double>(seconds < 0 ? 0 : seconds), [this] { return woken_ || !items_.empty(); });
        woken_ = false;
        return take();
    }
    // Ends the pop_for() that waits, or the next one, without an item
    void wake() {
        {
            std::lock_guard lock(mutex_);
            woken_ = true;
        }
        cv_.notify_all();
    }
    // The newest item, dropping the older ones
    std::optional<T> try_pop_newest() {
        std::lock_guard lock(mutex_);
        if (items_.empty()) return std::nullopt;
        std::optional<T> newest(std::move(items_.back()));
        items_.clear();
        return newest;
    }
    void clear() {
        std::lock_guard lock(mutex_);
        items_.clear();
    }
    size_t size() const {
        std::lock_guard lock(mutex_);
        return items_.size();
    }

private:
    std::optional<T> take() {
        if (items_.empty()) return std::nullopt;
        std::optional<T> item(std::move(items_.front()));
        items_.pop_front();
        return item;
    }
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<T> items_;
    bool woken_ = false;
    const size_t max_size_;
};

}  // namespace etvr
