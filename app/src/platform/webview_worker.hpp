// What the browser windows of all systems share: the control function's calls are passed on to the window's thread
#pragma once
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "platform/webview.hpp"

namespace etvr::webview {

struct ScriptResult {
    enum class Kind { Text, Other, Failed };
    Kind kind = Kind::Failed;
    std::string text;
};

class WindowBase : public Window {
public:
    using ScriptDone = std::function<void(ScriptResult)>;

    WindowBase() : shared_(std::make_shared<Shared>()) { shared_->window = this; }
    ~WindowBase() override { shared_->window = nullptr; }

    // Any thread
    bool wait_closed(double seconds) override;
    std::optional<std::string> current_url() override;
    std::optional<std::string> run_js(const std::string& expression) override;
    void close() override;

    // Ends the wait of the window's event loop
    virtual void wake() = 0;
    // The event loop goes on until this is true: the window is closed and the control function has returned
    bool finished() const;

protected:
    // Any thread. Runs work on the window's thread later, or never once its loop has ended
    virtual void on_window_thread(std::function<void()> work) = 0;

    // The rest is called on the window's thread
    virtual std::optional<std::string> page_url() = 0;  // nullopt before the first page and once closed
    // Calls done on the window's thread, at once or later
    virtual void evaluate(const std::string& expression, ScriptDone done) = 0;
    virtual void close_window() = 0;  // nothing when already closed
    void mark_closed();               // the implementation reports every way of closing with it

private:
    friend class Worker;
    struct Shared {
        std::mutex mutex;
        std::condition_variable changed;
        bool closed = false, control_done = false;
        WindowBase* window = nullptr;  // window's thread
    };
    // Waits for the answer that start brings about on the window's thread; nullopt once the window is closed
    template <class T> std::optional<T> ask(std::function<void(WindowBase&, std::function<void(T)> answer)> start);

    std::shared_ptr<Shared> shared_;
};

// Runs the control function on its own thread
class Worker {
public:
    Worker(WindowBase& window, const std::function<void(Window&)>& control);
    ~Worker() { thread_.join(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    // After the event loop: throws what the control function threw, which also closed the window
    void finish();

private:
    std::exception_ptr error_;
    std::thread thread_;
};

}  // namespace etvr::webview
