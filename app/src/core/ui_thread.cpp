#include "core/ui_thread.hpp"

#include <algorithm>
#include <exception>
#include <mutex>
#include <vector>

#include "core/clock.hpp"
#include "core/log.hpp"

namespace etvr::ui_thread {
namespace {

const log::Logger logger("ui_thread");

struct Item {
    double due;
    std::function<void()> work;
};
std::mutex mutex;
std::vector<Item> items;  // in posting order
std::function<void()> wake_ui;
bool closed = false;

}  // namespace

void post(std::function<void()> work) { post_after(0, std::move(work)); }

void post_after(double seconds, std::function<void()> work) {
    // Under the lock: the window must outlive the call
    std::lock_guard lock(mutex);
    if (closed) return;
    items.push_back({now_s() + seconds, std::move(work)});
    if (wake_ui) wake_ui();
}

void drain() {
    std::vector<Item> due;
    {
        std::lock_guard lock(mutex);
        const double now = now_s();
        const auto later = std::stable_partition(items.begin(), items.end(), [&](const Item& i) { return i.due <= now; });
        due.assign(std::make_move_iterator(items.begin()), std::make_move_iterator(later));
        items.erase(items.begin(), later);
    }
    std::stable_sort(due.begin(), due.end(), [](const Item& a, const Item& b) { return a.due < b.due; });
    for (Item& item : due) {
        try {
            item.work();
        } catch (const std::exception& e) {
            logger.error("UI work failed: {}", e.what());
        }
    }
}

double next_due() {
    std::lock_guard lock(mutex);
    if (items.empty()) return -1;
    const auto first = std::min_element(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.due < b.due; });
    return std::max(0.0, first->due - now_s());
}

void set_wake(std::function<void()> wake) {
    std::lock_guard lock(mutex);
    wake_ui = std::move(wake);
}

void close() {
    std::lock_guard lock(mutex);
    closed = true;
    items.clear();
    wake_ui = nullptr;
}

}  // namespace etvr::ui_thread
