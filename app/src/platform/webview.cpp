#include "platform/webview_worker.hpp"

#include <chrono>
#include <stdexcept>
#include <utility>

namespace etvr::webview {

template <class T>
std::optional<T> WindowBase::ask(std::function<void(WindowBase&, std::function<void(T)> answer)> start) {
    const auto shared = shared_;
    const auto result = std::make_shared<std::optional<T>>();
    {
        std::lock_guard lock(shared->mutex);
        if (shared->closed) return std::nullopt;
    }
    on_window_thread([shared, result, start = std::move(start)] {
        if (!shared->window) return;
        start(*shared->window, [shared, result](T value) {
            {
                std::lock_guard lock(shared->mutex);
                *result = std::move(value);
            }
            shared->changed.notify_all();
        });
    });
    std::unique_lock lock(shared->mutex);
    shared->changed.wait(lock, [&] { return shared->closed || result->has_value(); });
    return std::move(*result);
}

bool WindowBase::wait_closed(double seconds) {
    std::unique_lock lock(shared_->mutex);
    return shared_->changed.wait_for(lock, std::chrono::duration<double>(seconds < 0 ? 0 : seconds), [this] { return shared_->closed; });
}

std::optional<std::string> WindowBase::current_url() {
    const auto url = ask<std::optional<std::string>>([](WindowBase& window, auto answer) { answer(window.page_url()); });
    return url && *url != "about:blank" ? *url : std::nullopt;  // WebView2 shows that until the first page
}

std::optional<std::string> WindowBase::run_js(const std::string& expression) {
    auto result = ask<ScriptResult>([expression](WindowBase& window, auto answer) { window.evaluate(expression, std::move(answer)); });
    if (!result) throw std::runtime_error("the window is closed");
    if (result->kind == ScriptResult::Kind::Failed) throw std::runtime_error("the page is not ready");
    if (result->kind == ScriptResult::Kind::Other) return std::nullopt;
    return std::move(result->text);
}

void WindowBase::close() {
    on_window_thread([shared = shared_] {
        if (shared->window) shared->window->close_window();
    });
}

bool WindowBase::finished() const {
    std::lock_guard lock(shared_->mutex);
    return shared_->closed && shared_->control_done;
}

void WindowBase::mark_closed() {
    {
        std::lock_guard lock(shared_->mutex);
        shared_->closed = true;
    }
    shared_->changed.notify_all();
    wake();
}

Worker::Worker(WindowBase& window, const std::function<void(Window&)>& control)
    : thread_([this, &window, &control] {
          try {
              control(window);
          } catch (...) {
              error_ = std::current_exception();
              window.close();
          }
          {
              std::lock_guard lock(window.shared_->mutex);
              window.shared_->control_done = true;
          }
          window.wake();
      }) {}

void Worker::finish() {
    if (error_) std::rethrow_exception(error_);
}

}  // namespace etvr::webview
