#include "contrib/report_session.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <iterator>
#include <system_error>
#include <tuple>
#include <utility>

#include "contrib/operation.hpp"
#include "contrib/unicode_text.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/version.hpp"
#include "next/next_model.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"

namespace etvr::contrib {
namespace {
namespace fs = paths::fs;
const log::Logger logger("report_session");
}  // namespace

std::string app_details(const Settings& settings) {
    const std::pair<const char*, bool> trackers[] = {{"NEXT", settings.gui_NEXT},
                                                     {"LEAP", settings.gui_LEAP},
                                                     {"DADDY", settings.gui_DADDY},
                                                     {"AHRAC", settings.gui_AHRAC},
                                                     {"RANSAC3D", settings.gui_RANSAC3D}};
    std::string on;
    for (const auto& [name, enabled] : trackers)
        if (enabled) on += (on.empty() ? "" : ", ") + std::string(name);
    const auto yes_no = [](bool value) { return value ? "True" : "False"; };
    return fmt::format("App: {}\nOS: {} ({})\nBuild: C++{}\nSetup mode: {}\nTracker: {}\nNEXT model: {}\nGPU: {}\npyVRCFT: {}", kAppName,
                       os::description(), os::machine(), kReleaseBuild ? " release" : "", settings.gui_setup_mode, on.empty() ? "none" : on,
                       variant_from_settings(settings), yes_no(settings.gui_use_gpu), yes_no(settings.gui_pyvrcft));
}

struct ReportSession::Impl {
    // What a report is made of. The same again resumes the encrypted one
    struct Contents {
        std::string description;
        std::vector<fs::path> logs;
        Terms terms;
        bool operator==(const Contents& other) const {
            return description == other.description && logs == other.logs && terms.version == other.terms.version;
        }
    };

    const Options options;
    const std::function<void()> on_change;
    State state;
    std::optional<ServiceConfig> config;
    // The worker's while one runs
    std::unique_ptr<ContributionClient> client;
    std::optional<std::pair<Contents, std::string>> pending;  // prepared but not delivered, with its ID
    Operation operation{"bug_report.error_unreachable", "bug_report.error_failed"};

    static Options with_defaults(Options options) {
        if (options.client.directory.empty()) options.client.directory = issue_home();
        if (!options.verify)
            options.verify = [](const std::string& service, const Event& cancel, const ProgressCallback& progress) {
                return verify_in_app(service, cancel, progress);
            };
        return options;
    }
    Impl(Options given, std::function<void()> changed) : options(with_defaults(std::move(given))), on_change(std::move(changed)) {}
    ~Impl() { operation.stop(); }

    std::string description() const { return std::string(unicode::strip(state.description)); }
    bool consented() const { return state.agree && state.agree_transfer; }

    // work runs on the worker thread; what it returns is done to the state afterwards, on the UI thread
    void run(std::function<std::function<void()>()> work) {
        if (state.busy) return;
        state.busy = true;
        const auto result = std::make_shared<std::function<void()>>();
        operation.start(
            [this, work = std::move(work), result] {
                if (!client) client = std::make_unique<ContributionClient>(options.client);
                const std::unique_ptr<FileLock> lock = client->exclusive();
                *result = work();
            },
            [this, result](const std::string& error) {
                state.busy = state.sending = false;
                state.progress.reset();
                if (error.empty()) {
                    (*result)();
                } else {
                    state.status = !config && error == tr("bug_report.error_unreachable") ? tr("bug_report.notice_unreachable") : error;
                    if (!config) show_line("bug_report.notice_unreachable");
                }
                if (on_change) on_change();
            });
    }

    void show_line(const char* key) { state.notice = {{NoticeLine::Style::Body, tr(key)}}; }

    void load_config() {
        run([this]() -> std::function<void()> {
            return [this, loaded = client->config(&operation.stopping())] {
                config = loaded;
                if (const auto terms = config->terms.find(Kind::Issue); terms != config->terms.end())
                    state.notice = layout_notice(terms->second.text, false);
                state.status = config->enabled ? quota_message(config->issue_quota_full, Kind::Issue) : tr("bug_report.status_closed");
            };
        });
    }

    Contents contents() const {
        Contents report{description(), {}, config->terms.at(Kind::Issue)};
        if (state.include_details && options.details) {
            try {
                report.description += "\n\n--- App details ---\n" + options.details();
            } catch (const std::exception& e) {
                logger.warning("Could not add app details to the bug report: {}", e.what());
            }
        }
        report.description = std::string(unicode::prefix(report.description, static_cast<size_t>(kMaxDescription)));
        const fs::path current = log::current_log_path();
        std::error_code ec;
        if (state.include_log && !current.empty() && fs::is_regular_file(current, ec)) report.logs.push_back(current);
        if (state.include_previous)
            if (const auto earlier = previous_log(current)) report.logs.push_back(*earlier);
        return report;
    }

    // Worker thread. The undelivered reports a new one replaces must not pile up
    void discard_unsent() {
        for (const Receipt& receipt : client->receipts()) {
            if (receipt.state != "prepared" && receipt.state != "uploading") continue;
            try {
                client->withdraw(receipt.id, &operation.cancel());
            } catch (const Error&) {
            } catch (const http::Error&) {
            } catch (const fs::filesystem_error&) {
            }
        }
    }

    // Worker thread
    std::string prepare(const Contents& report, const ProgressCallback& progress) {
        discard_unsent();
        const private_files::TempDir folder("logs-", client->directory());
        std::vector<fs::path> tails;
        for (const fs::path& log : report.logs) {
            tails.push_back(folder.path() / fmt::format("log-{}.txt", tails.size() + 1));
            write_tail(log, tails.back());
        }
        return client->prepare_issue(report.description, tails, report.terms, operation.cancel(), progress);
    }

    void show_progress(const std::string& text, int64_t done, int64_t total) {
        state.progress.reset();
        state.status = text;
        if (total > 0) {
            state.progress = static_cast<double>(done) / static_cast<double>(total);
            state.status = tr("bug_report.progress", {{"text", text}, {"percent", std::to_string(percent_of(done, total))}});
        }
        if (on_change) on_change();
    }

    void send() {
        const Contents report = contents();
        state.agree = state.agree_transfer = false;
        state.status = tr("bug_report.status_encrypting");
        state.sending = true;
        run([this, report]() -> std::function<void()> {
            const ProgressCallback progress =
                operation.progress([this](const std::string& text, int64_t done, int64_t total) { show_progress(text, done, total); });
            if (!pending || !(pending->first == report)) {
                pending.reset();  // about to be withdrawn
                pending.emplace(report, prepare(report, progress));
            }
            const std::string id = pending->second;
            const std::string outcome =
                client->resume(id, options.verify, [](const Terms&) { return false; }, operation.cancel(), progress);
            return [this, id, outcome] {
                pending.reset();
                state.status.clear();
                state.description.clear();
                if (outcome == "pending" || outcome == "approved") state.sent = Sent{id, tr("bug_report.sent_title"), tr("bug_report.sent_text")};
                else state.sent = Sent{id, tr("bug_report.status_title", {{"state", outcome}}), tr("bug_report.status_text")};
            };
        });
    }
};

ReportSession::ReportSession(Options options, std::function<void()> on_change)
    : impl_(std::make_unique<Impl>(std::move(options), std::move(on_change))) {
    impl_->state.description = tr("bug_report.description_template");
    impl_->state.status = tr("bug_report.status_connecting");
    impl_->show_line("bug_report.notice_loading");
    impl_->load_config();
}

ReportSession::~ReportSession() = default;

const ReportSession::State& ReportSession::state() const { return impl_->state; }

void ReportSession::set_description(std::string text) {
    if (!impl_->state.busy) impl_->state.description = std::move(text);
}
void ReportSession::set_include_log(bool on) {
    if (!impl_->state.busy) impl_->state.include_log = on;
}
void ReportSession::set_include_previous(bool on) {
    if (!impl_->state.busy) impl_->state.include_previous = on;
}
void ReportSession::set_include_details(bool on) {
    if (!impl_->state.busy) impl_->state.include_details = on;
}
void ReportSession::set_agree(bool on) {
    if (!impl_->state.busy) impl_->state.agree = on;
}
void ReportSession::set_agree_transfer(bool on) {
    if (!impl_->state.busy) impl_->state.agree_transfer = on;
}

void ReportSession::show() {
    if (!impl_->config) impl_->load_config();
}

bool ReportSession::can_send() const {
    const auto& config = impl_->config;
    const std::string text = impl_->description();
    return !impl_->state.busy && !impl_->state.sent && config && config->enabled && config->terms.count(Kind::Issue) && impl_->consented() &&
           !text.empty() && unicode::length(text) <= static_cast<size_t>(kMaxDescription);
}

std::string ReportSession::send_hint() const {
    if (!impl_->config || !impl_->config->enabled) return "";
    if (impl_->description().empty()) return tr("bug_report.hint_describe");
    if (!impl_->consented()) return tr("bug_report.hint_tick_both");
    return "";
}

void ReportSession::send() {
    if (can_send()) impl_->send();
}

void ReportSession::new_report() {
    if (impl_->state.busy) return;
    impl_->state.sent.reset();
    impl_->state.description = tr("bug_report.description_template");
    impl_->state.status.clear();
}

bool ReportSession::close() {
    if (!impl_->state.busy) return true;
    impl_->operation.pause();
    impl_->state.status = tr("bug_report.status_stopping");
    return false;
}

}  // namespace etvr::contrib
