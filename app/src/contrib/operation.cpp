#include "contrib/operation.hpp"

#include <fmt/format.h>

#include <cmath>
#include <exception>
#include <filesystem>
#include <typeinfo>
#include <utility>

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"

namespace etvr::contrib {
namespace {
const log::Logger logger("contributions");
}

Operation::Operation(const char* connection_error, const char* other_error)
    : connection_error_(connection_error), other_error_(other_error) {}

void Operation::start(std::function<void()> work, std::function<void(const std::string& error)> done) {
    if (thread_.joinable()) thread_.join();
    cancel_.clear();
    thread_ = std::thread([this, work = std::move(work), done = std::move(done)] {
        log::set_thread_name("contributions");
        std::string error;
        try {
            work();
        } catch (const Paused& e) {
            error = e.what();
        } catch (const http::Error&) {
            error = tr(connection_error_);
        } catch (const Error& e) {
            error = e.what();
        } catch (const std::filesystem::filesystem_error& e) {
            // Without its text, which holds private paths
            logger.warning("Contribution operation failed: {}", e.code().message());
            error = tr(other_error_);
        } catch (const std::exception& e) {
            logger.warning("Contribution operation failed: {}", typeid(e).name());
            error = tr(other_error_);
        }
        post([done, error] { done(error); });
    });
}

void Operation::stop() {
    alive_.reset();
    stopping_.set();
    cancel_.set();
    if (thread_.joinable()) thread_.join();
}

void Operation::post(std::function<void()> work, double delay_s) const {
    ui_thread::post_after(delay_s, [alive = alive_ref_, work = std::move(work)] {
        if (!alive.expired()) work();
    });
}

ProgressCallback Operation::progress(std::function<void(const std::string& text, int64_t done, int64_t total)> show) const {
    return [this, show = std::move(show), last = 0.0](const std::string& text, int64_t done, int64_t total) mutable {
        if (now_s() - last <= 0.1 && done != total) return;
        last = now_s();
        post([show, text, done, total] { show(text, done, total); });
    };
}

int percent_of(int64_t done, int64_t total) {
    return static_cast<int>(std::nearbyint(100.0 * static_cast<double>(done) / static_cast<double>(total)));
}

std::string mib_text(int64_t bytes) { return fmt::format("{:.1f}", static_cast<double>(bytes) / (1024.0 * 1024.0)); }

}  // namespace etvr::contrib
