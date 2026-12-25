// Runs work on the UI thread (Tk's root.after). The UI installs the wake function and drains the queue every frame
#pragma once
#include <functional>

namespace etvr::ui_thread {

// From any thread. Dropped after close()
void post(std::function<void()> work);
void post_after(double seconds, std::function<void()> work);
// UI thread: runs what is due. Exceptions are logged, never thrown
void drain();
// Seconds until the next delayed item, or a negative number when there is none
double next_due();
void set_wake(std::function<void()> wake);
void close();

}  // namespace etvr::ui_thread
