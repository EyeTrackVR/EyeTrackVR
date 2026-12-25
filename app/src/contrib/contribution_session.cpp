#include "contrib/contribution_session.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

#include "contrib/operation.hpp"
#include "contrib/unicode_text.hpp"
#include "core/i18n.hpp"

namespace etvr::contrib {
namespace {

namespace fs = paths::fs;

constexpr double kConfigRetryS = 15;  // before asking an unreachable service again

std::string state_text(const std::string& state) {
    for (const char* known : {"prepared", "uploading", "pending", "approved", "rejected", "withdrawn", "cancelled"})
        if (state == known) return tr("contributions.state_" + state);
    // str.capitalize() for a word this release doesn't know
    std::string text = state;
    for (size_t i = 0; i < text.size(); ++i) {
        const bool letter = i == 0 ? text[i] >= 'a' && text[i] <= 'z' : text[i] >= 'A' && text[i] <= 'Z';
        if (letter) text[i] = static_cast<char>(text[i] ^ 0x20);
    }
    return text;
}

bool is_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

std::string without_trailing_dots(std::string text) {
    for (bool cut = true; cut;) {
        cut = false;
        for (const std::string_view end : {".", "…", "。", " "}) {
            if (text.size() < end.size() || text.compare(text.size() - end.size(), end.size(), end) != 0) continue;
            text.resize(text.size() - end.size());
            cut = true;
        }
    }
    return text;
}

}  // namespace

const std::vector<std::string>& hmd_suggestions() {
    static const std::vector<std::string> all = {
        "Valve Index",    "HTC Vive",      "HTC Vive Pro / Pro 2", "Bigscreen Beyond", "Bigscreen Beyond 2 / 2e", "Meta Quest 2",
        "Meta Quest 3",   "Meta Quest 3S", "Meta Quest Pro",       "Pimax Crystal",    "Pico 4",                  "Varjo Aero",
        "HP Reverb G2",   "PlayStation VR2", "Shiftall MeganeX",   "Somnium VR1",
    };
    return all;
}

std::string hmd_hint(std::string_view typed) {
    const std::string valid = unicode::to_valid(typed);
    const std::string_view text = unicode::strip(valid);
    const std::string most = std::to_string(kMaxHmd);
    if (text.empty()) return tr("contributions.hmd_hint_empty");
    try {
        return tr("contributions.hmd_hint_ok", {{"count", std::to_string(unicode::length(clean_hmd(typed)))}, {"max", most}});
    } catch (const Error&) {
        return tr("contributions.hmd_hint_too_long", {{"max", most}, {"count", std::to_string(unicode::length(text))}});
    }
}

struct ContributionSession::Impl {
    struct Question {  // about newer terms, from the worker
        Event answered;
        bool accepted = false;
    };

    CaptureEngine& engine;
    const std::function<void()> on_change;
    ContributionClient client;
    const Verifier verify;
    State state;
    std::optional<ServiceConfig> config;
    std::optional<fs::path> recording;  // attached, not yet sealed
    std::string sealed;                 // the submission made of this session's recording
    std::string resumed;                // the one the Upload page took from the history
    std::shared_ptr<Question> question;
    bool retry_planned = false;
    Operation operation{"contributions.error_connection", "contributions.error_operation"};

    Impl(CaptureEngine& capture, std::function<void()> changed, Options options)
        : engine(capture),
          on_change(std::move(changed)),
          client(std::move(options.client)),
          verify(options.verify ? std::move(options.verify)
                                : [](const std::string& service, const Event& cancel, const ProgressCallback& progress) {
                                      return verify_in_app(service, cancel, progress);
                                  }) {}

    ~Impl() {
        if (state.capturing) engine.stop();
        operation.stop();
    }

    bool blocked() const { return state.busy || state.capturing; }
    bool consented() const { return state.agree && state.agree_sensitive; }
    const std::string& receipt() const { return resumed.empty() ? sealed : resumed; }
    const HistoryRow* row(std::string_view sid) const {
        const auto found = std::find_if(state.history.begin(), state.history.end(), [&](const HistoryRow& r) { return r.id == sid; });
        return found == state.history.end() ? nullptr : &*found;
    }
    void changed() const {
        if (on_change) on_change();
    }

    void reset_consent() { state.agree = state.agree_sensitive = false; }

    void show_notice(const Terms& terms) {
        state.notice = layout_notice(terms.text, false);
        state.notice_error.clear();
        state.notice_version = version_label(terms.version);
        reset_consent();
    }

    void refresh_history(const std::string& select = "") {
        const std::string wanted = select.empty() ? state.selected : select;
        state.history.clear();
        for (const Receipt& receipt : client.receipts()) {
            if (receipt.kind != Kind::Dataset) continue;
            const std::string word = receipt.state.empty() ? "prepared" : receipt.state;
            state.history.push_back({receipt.id, receipt.prepared, receipt.hmd.value_or(""), word, state_text(word), receipt.size});
        }
        state.selected = row(wanted) ? wanted : "";
    }

    // ---- The recording

    void discard_recording() {
        if (const auto path = std::exchange(recording, std::nullopt)) engine.discard(*path);
    }

    // A new recording or a new session takes its place
    void clear_recording() {
        discard_recording();
        sealed.clear();
        state.selection = tr("contributions.selection_pending");
        reset_consent();
    }

    void start_capture() {
        if (unicode::strip(unicode::to_valid(state.hmd)).empty()) {
            state.step = Step::Setup;
            state.status = tr("contributions.status_enter_hmd_record");
            return;
        }
        // The engine posts its calls and outlives this object, so they go through the operation's guard
        const auto guarded = [this](auto call) {
            return [this, call, guard = std::weak_ptr(alive)](auto... values) {
                if (guard.expired()) return;
                call(values...);
                changed();
            };
        };
        CaptureListener listener;
        listener.status = guarded([this](const std::string& text) { state.capture_status = text; });
        listener.progress = guarded([this](int current, int total) { capture_progress(current, total); });
        listener.finished = guarded([this](const std::optional<fs::path>& zip) { capture_finished(zip); });
        state.capture_status.clear();
        if (!engine.start(state.use_overlay, std::move(listener))) {
            state.status = std::exchange(state.capture_status, {});
            return;
        }
        clear_recording();
        state.capturing = true;
        state.step = Step::Capture;
        state.capture_progress.reset();
        state.capture_detail.clear();
        state.status.clear();
    }

    void capture_progress(int current, int total) {
        if (!state.capturing || total <= 0) return;
        state.capture_progress = static_cast<double>(current) / total;
        state.capture_detail = tr("contributions.capture_step", {{"current", std::to_string(current)},
                                                                 {"total", std::to_string(total)},
                                                                 {"percent", std::to_string(percent_of(current, total))}});
    }

    void capture_finished(const std::optional<fs::path>& zip) {
        state.capturing = false;
        state.capture_progress.reset();
        state.capture_detail.clear();
        std::error_code ec;
        const auto size = zip ? fs::file_size(*zip, ec) : 0;
        if (zip && !ec && is_file(*zip)) {
            fs::path resolved = fs::weakly_canonical(*zip, ec);
            recording = ec ? *zip : std::move(resolved);
            sealed.clear();
            state.selection = tr("contributions.selection_attached", {{"size", mib_text(static_cast<int64_t>(size))}});
            reset_consent();
            state.tab = Tab::Record;
            state.step = Step::Agreement;
            state.status.clear();
        } else {
            clear_recording();
            state.step = Step::Capture;
            state.status = tr("contributions.status_capture_unfinished");
        }
    }

    // ---- Operations. work runs on the worker thread; what it returns is done to the state afterwards, on the UI thread

    void run(std::function<std::function<void()>()> work, bool checking_service = false) {
        if (blocked()) return;
        state.busy = true;
        const auto result = std::make_shared<std::function<void()>>();
        operation.start(
            [this, work = std::move(work), result] {
                const std::unique_ptr<FileLock> lock = client.exclusive();
                *result = work();
            },
            [this, result, checking_service](const std::string& error) {
                state.busy = false;
                state.updated_terms.reset();
                question.reset();
                if (!state.upload_progress) state.upload_progress = 0;  // the bar must not go on moving
                refresh_history();
                if (error.empty()) {
                    (*result)();
                } else if (checking_service && error == tr("contributions.error_connection")) {
                    // The header already explains the retry. No upload has failed.
                    state.availability = tr("contributions.availability_offline");
                    retry_config();
                } else {
                    failed(error);
                }
                changed();
            });
    }

    void failed(const std::string& error) {
        state.status = error;
        if (!config) {
            // These two refusals ask for a newer app
            const bool outdated = error == tr("contributions_service.key_unverified") || error == tr("contributions_service.http_400");
            state.availability = tr(outdated ? "contributions.availability_update" : "contributions.availability_offline");
            retry_config();
        }
        if (!receipt().empty()) state.upload = UploadState::Paused;
    }

    void load_config() {
        run([this]() -> std::function<void()> {
            return [this, loaded = client.config(&operation.stopping())] { use_config(loaded); };
        }, /*checking_service=*/true);
    }

    void retry_config() {
        if (std::exchange(retry_planned, true)) return;
        operation.post(
            [this] {
                retry_planned = false;
                if (config) return;
                if (blocked()) return retry_config();
                load_config();
                changed();
            },
            kConfigRetryS);
    }

    void use_config(const ServiceConfig& loaded) {
        config = loaded;
        if (const auto terms = config->terms.find(Kind::Dataset); terms != config->terms.end()) show_notice(terms->second);
        state.availability = config->enabled ? "" : tr("contributions.availability_paused");
        state.status = config->enabled ? "" : tr("contributions.status_collection_closed");
        if (!config->enabled || config->quota_full.empty()) return;
        // Before a long recording: an upload prepared now waits on this computer
        const bool full = config->quota_full == "lifetime_quota";
        state.availability = tr(full ? "contributions.availability_full" : "contributions.availability_daily_limit");
        state.status = full ? quota_message(config->quota_full, Kind::Dataset) : tr("contributions.status_daily_limit");
    }

    void show_progress(const std::string& text, int64_t done, int64_t total) {
        std::string detail = text;
        state.upload_progress.reset();
        if (total > 0) {
            state.upload_progress = static_cast<double>(done) / static_cast<double>(total);
            detail = tr("contributions.progress_detail", {{"text", without_trailing_dots(text)},
                                                          {"done", mib_text(done)},
                                                          {"total", mib_text(total)},
                                                          {"percent", std::to_string(percent_of(done, total))}});
        }
        state.upload_detail = detail;
        // The Upload page shows it under the bar
        state.status = state.step == Step::Upload && state.tab == Tab::Record ? "" : detail;
        changed();
    }

    ProgressCallback progress() {
        return operation.progress([this](const std::string& text, int64_t done, int64_t total) { show_progress(text, done, total); });
    }

    // Worker thread
    bool ask_consent(const Terms& terms) {
        const auto asked = std::make_shared<Question>();
        operation.post([this, asked, terms] {
            question = asked;
            state.updated_terms = terms;
            changed();
        });
        while (!asked->answered.wait_for(0.2))
            if (operation.cancel().is_set()) return false;
        return asked->accepted;
    }

    // Worker thread
    std::string send(const std::string& sid) {
        return client.resume(sid, verify, [this](const Terms& terms) { return ask_consent(terms); }, operation.cancel(), progress());
    }

    std::function<void()> sent(const std::string& outcome) {
        return [this, outcome] {
            // The Upload page's title and text say how it went
            state.upload = outcome == "pending" || outcome == "approved" ? UploadState::Complete : UploadState::Updated;
            state.status.clear();
        };
    }

    void show_upload(const std::string& sid) {
        resumed = sid;
        state.tab = Tab::Record;
        state.step = Step::Upload;
        state.upload = UploadState::Uploading;
        state.upload_progress.reset();
        state.upload_detail.clear();
    }

    void start_upload() {
        const fs::path source = *recording;
        const std::string hmd = state.hmd;
        const Terms terms = config->terms.at(Kind::Dataset);
        reset_consent();
        show_upload("");
        run([this, source, hmd, terms] {
            const std::string sid = client.prepare(source, hmd, terms, operation.cancel(), progress());
            operation.post([this, sid] {
                sealed = sid;
                discard_recording();  // it is in the encrypted bundle now, from which uploads go on
                state.capture_status.clear();
                refresh_history(sid);
                changed();
            });
            return sent(send(sid));
        });
    }

    void resume(const std::string& sid) {
        show_upload(sid);
        run([this, sid] { return sent(send(sid)); });
    }

    std::shared_ptr<bool> alive = std::make_shared<bool>(true);  // for the engine's calls, which may come after the end
};

ContributionSession::ContributionSession(CaptureEngine& engine, std::function<void()> on_change, Options options)
    : impl_(std::make_unique<Impl>(engine, std::move(on_change), std::move(options))) {
    State& state = impl_->state;
    state.availability = tr("contributions.availability_connecting");
    state.selection = tr("contributions.selection_pending");
    if (const auto notice = bundled_notice()) impl_->show_notice(*notice);
    else state.notice_error = tr("contributions.notice_unavailable");
    impl_->refresh_history();
    engine.prepare();
    impl_->load_config();
}

ContributionSession::~ContributionSession() = default;

const ContributionSession::State& ContributionSession::state() const { return impl_->state; }

// ---- Input

void ContributionSession::set_tab(Tab tab) { impl_->state.tab = tab; }
void ContributionSession::set_hmd(std::string text) {
    if (!impl_->blocked()) impl_->state.hmd = std::move(text);
}
void ContributionSession::set_use_overlay(bool on) {
    if (!impl_->blocked()) impl_->state.use_overlay = on;
}
void ContributionSession::set_agree(bool on) {
    if (!impl_->blocked()) impl_->state.agree = on;
}
void ContributionSession::set_agree_sensitive(bool on) {
    if (!impl_->blocked()) impl_->state.agree_sensitive = on;
}
void ContributionSession::select(std::string_view sid) { impl_->state.selected = impl_->row(sid) ? std::string(sid) : ""; }

// ---- Steps

bool ContributionSession::can_navigate() const { return !impl_->blocked(); }
bool ContributionSession::shows_continue() const {
    return impl_->state.step == Step::Setup || (impl_->state.step == Step::Capture && impl_->recording);
}

bool ContributionSession::next() {
    State& state = impl_->state;
    if (!can_navigate() || !shows_continue()) return false;
    if (state.step == Step::Setup) {
        try {
            clean_hmd(state.hmd);
        } catch (const Error&) {
            state.status = tr("contributions.status_enter_hmd", {{"max", std::to_string(kMaxHmd)}});
            return false;
        }
        impl_->state.step = Step::Capture;
    } else {
        if (!is_file(*impl_->recording)) {
            state.status = tr("contributions.status_capture_first");
            return false;
        }
        impl_->reset_consent();
        impl_->state.step = Step::Agreement;
    }
    state.status.clear();
    return true;
}

void ContributionSession::back() {
    if (!can_navigate()) return;
    switch (impl_->state.step) {
        case Step::Setup: break;
        case Step::Capture: impl_->state.step = Step::Setup; break;
        case Step::Agreement: impl_->state.step = impl_->recording ? Step::Capture : Step::Setup; break;
        case Step::Upload: impl_->state.step = Step::Agreement; break;
    }
}

bool ContributionSession::can_start_capture() const { return !impl_->blocked(); }
void ContributionSession::start_capture() {
    if (can_start_capture()) impl_->start_capture();
}
void ContributionSession::stop_capture() {
    if (!impl_->state.capturing) return;
    impl_->engine.stop();
    impl_->state.status = tr("contributions.status_stopping_capture");
}

bool ContributionSession::can_upload() const {
    const auto& config = impl_->config;
    return !impl_->blocked() && impl_->recording && impl_->sealed.empty() && config && config->enabled && config->terms.count(Kind::Dataset) &&
           impl_->consented();
}
std::string ContributionSession::upload_hint() const {
    if (!impl_->consented()) return tr("contributions.hint_tick_both");
    if (!impl_->config) return tr("contributions.hint_waiting_service");
    if (!impl_->config->enabled) return tr("contributions.hint_uploads_closed");
    return "";
}
void ContributionSession::start_upload() {
    if (can_upload()) impl_->start_upload();
}
void ContributionSession::pause() {
    if (impl_->state.busy) impl_->operation.pause();
}

bool ContributionSession::can_start_over() const { return !impl_->blocked(); }
void ContributionSession::start_over() {
    if (!can_start_over()) return;
    impl_->clear_recording();
    impl_->resumed.clear();
    impl_->state.upload = UploadState::Ready;
    impl_->state.capture_status.clear();
    impl_->state.step = Step::Setup;
    impl_->state.status.clear();
}

std::string ContributionSession::upload_receipt() const { return impl_->receipt(); }
bool ContributionSession::can_back_up_receipt() const { return !impl_->blocked() && impl_->row(impl_->receipt()); }
bool ContributionSession::can_resume_upload() const { return impl_->state.upload == UploadState::Paused && can_back_up_receipt(); }
void ContributionSession::resume_upload() {
    if (can_resume_upload()) impl_->resume(impl_->receipt());
}

// ---- Past contributions

bool ContributionSession::can_resume(std::string_view sid) const {
    const HistoryRow* row = impl_->row(sid);
    return !impl_->blocked() && row && !is_finished(row->state);
}
bool ContributionSession::can_refresh(std::string_view sid) const {
    const HistoryRow* row = impl_->row(sid);
    return !impl_->blocked() && row && is_finished(row->state);
}
bool ContributionSession::can_withdraw(std::string_view sid) const {
    const HistoryRow* row = impl_->row(sid);
    return !impl_->blocked() && row && row->state != "withdrawn";
}

void ContributionSession::resume(std::string_view sid) {
    if (sid.empty()) impl_->state.status = tr("contributions.status_select_first");
    else if (can_resume(sid)) impl_->resume(std::string(sid));
}

void ContributionSession::refresh(std::string_view sid) {
    if (sid.empty()) impl_->state.status = tr("contributions.status_select_first");
    if (!can_refresh(sid)) return;
    impl_->run([impl = impl_.get(), sid = std::string(sid)]() -> std::function<void()> {
        impl->send(sid);
        return [impl] { impl->state.status.clear(); };  // the list shows the new status
    });
}

void ContributionSession::withdraw(std::string_view sid) {
    if (sid.empty()) impl_->state.status = tr("contributions.status_select_first");
    if (!can_withdraw(sid)) return;
    impl_->run([impl = impl_.get(), sid = std::string(sid)]() -> std::function<void()> {
        const bool hosted = impl->client.withdraw(sid, &impl->operation.stopping()) == "withdrawn";
        return [impl, hosted] {
            impl->state.status = tr(hosted ? "contributions.status_withdrawn" : "contributions.status_local_cancelled");
        };
    });
}

void ContributionSession::note_id_copied() { impl_->state.status = tr("contributions.status_id_copied"); }

std::string ContributionSession::receipt_file_name(std::string_view sid) { return std::string(sid) + ".receipt.json"; }

void ContributionSession::export_receipt(std::string_view sid, const fs::path& destination) {
    const char* outcome = "contributions.status_receipt_saved";
    if (sid.empty()) {
        outcome = "contributions.status_select_first";
    } else {
        try {
            impl_->client.export_receipt(sid, destination);
        } catch (const Error&) {
            outcome = "contributions.status_receipt_save_failed";
        } catch (const fs::filesystem_error&) {
            outcome = "contributions.status_receipt_save_failed";
        }
    }
    impl_->state.status = tr(outcome);
}

void ContributionSession::import_receipt(const fs::path& source) {
    const char* outcome = "contributions.status_receipt_restored";
    try {
        impl_->refresh_history(impl_->client.import_receipt(source));
    } catch (const Error&) {
        outcome = "contributions.status_receipt_restore_failed";
    } catch (const fs::filesystem_error&) {
        outcome = "contributions.status_receipt_restore_failed";
    }
    impl_->state.status = tr(outcome);
}

void ContributionSession::answer_terms(bool accepted) {
    impl_->state.updated_terms.reset();
    const auto question = std::exchange(impl_->question, nullptr);
    if (!question) return;
    question->accepted = accepted;
    question->answered.set();
}

bool ContributionSession::close() {
    if (impl_->state.capturing) {
        stop_capture();
        impl_->state.status = tr("contributions.status_stopping_recording");
        return false;
    }
    if (impl_->state.busy) {
        impl_->operation.pause();
        impl_->state.status = tr("contributions.status_pausing");
        return false;
    }
    return true;
}

}  // namespace etvr::contrib
