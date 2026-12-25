// The Contribute data page without its widgets: Setup, Capture, Agreement, Upload, and the list of past contributions
// (the logic of contributions/window.py). The UI shows state() and calls the actions
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "contrib/capture_engine.hpp"
#include "contrib/client.hpp"
#include "contrib/notice.hpp"
#include "contrib/verification.hpp"
#include "core/paths.hpp"

namespace etvr::contrib {

// Suggestions for the headset field; any text is fine
const std::vector<std::string>& hmd_suggestions();
// The line under the headset field for what is typed
std::string hmd_hint(std::string_view typed);

// UI thread only. Work with disk or network runs on a worker thread, one operation at a time, and reports back through
// ui_thread::post
class ContributionSession {
public:
    enum class Tab { Record, History };
    enum class Step { Setup, Capture, Agreement, Upload };
    enum class UploadState { Ready, Uploading, Paused, Complete, Updated };

    struct HistoryRow {
        std::string id;        // show the first 8 characters
        std::string prepared;  // "2026-10-20"
        std::string hmd;
        std::string state;       // as in the receipt
        std::string state_text;  // translated
        int64_t size = 0;        // bytes
    };

    struct State {
        Tab tab = Tab::Record;
        Step step = Step::Setup;
        UploadState upload = UploadState::Ready;
        bool busy = false;       // an operation runs
        bool capturing = false;  // a recording runs

        // Input. Read only here: use the setters
        std::string hmd;
        bool use_overlay = true;
        bool agree = false, agree_sensitive = false;

        // Texts, translated. "" hides the line
        std::string availability;  // under the header
        std::string status;        // the footer: errors and live progress
        std::string selection;     // the attached recording
        std::string capture_status;
        std::string capture_detail;     // only while capturing
        std::string upload_detail;
        std::string notice_version;

        std::vector<NoticeLine> notice;  // without its title
        std::string notice_error;        // instead of the notice, when even the bundled one can't be read

        std::optional<double> capture_progress;  // 0..1, nullopt: not known yet
        std::optional<double> upload_progress;

        std::vector<HistoryRow> history;  // newest first
        std::string selected;             // the ID of the chosen row, or ""
        // The agreement changed before a resumed upload: ask with these terms and both checkboxes, then answer_terms()
        std::optional<Terms> updated_terms;
    };

    struct Options {
        ContributionClient::Options client;
        Verifier verify;  // empty: verify_in_app
    };

    // Reads the receipts, shows the bundled agreement, tells the engine to prepare() and asks the service for its state.
    // Throws Error or filesystem_error when the private folder can't be used (show data_collection.storage_error).
    // engine must outlive this. on_change: the state has changed outside a call of the UI's, e.g. to redraw
    ContributionSession(CaptureEngine& engine, std::function<void()> on_change = {}, Options options = {});
    // Pauses a running operation and waits for its thread. Requests end at once
    ~ContributionSession();
    ContributionSession(const ContributionSession&) = delete;

    const State& state() const;

    // ---- Input ----

    void set_tab(Tab tab);
    void set_hmd(std::string text);
    void set_use_overlay(bool on);
    void set_agree(bool on);
    void set_agree_sensitive(bool on);
    void select(std::string_view sid);  // a history row, or ""

    // ---- Steps. Each does nothing while its can_ is false ----

    bool can_navigate() const;   // Back and Continue: nothing runs
    bool shows_continue() const;  // Setup, and Capture with a recording attached. Agreement has "Verify and upload" instead
    // False when the field on this step needs attention first; the status says which
    bool next();
    void back();

    bool can_start_capture() const;
    void start_capture();
    void stop_capture();

    bool can_upload() const;          // "Verify and upload"
    std::string upload_hint() const;  // why not, or ""
    void start_upload();
    void pause();  // the running upload. Ends within moments, keeping everything for resume. A withdrawal goes on
    // A new recording: back to Setup. The attached recording is deleted
    bool can_start_over() const;
    void start_over();

    // The submission the Upload page is about: "" before one was prepared
    std::string upload_receipt() const;
    bool can_back_up_receipt() const;  // it is on this computer and nothing runs
    bool can_resume_upload() const;    // paused, with its receipt on this computer
    void resume_upload();

    // ---- Past contributions. "" for sid (nothing selected) only sets a status line ----

    bool can_resume(std::string_view sid) const;   // its upload has not finished
    bool can_refresh(std::string_view sid) const;  // it has
    bool can_withdraw(std::string_view sid) const;
    void resume(std::string_view sid);    // moves to the Upload page
    void refresh(std::string_view sid);   // asks for its status and stays
    void withdraw(std::string_view sid);  // after the UI's own confirmation
    void note_id_copied();                // the status line after the UI put the ID on the clipboard

    static std::string receipt_file_name(std::string_view sid);  // the suggested name of a backup
    // The path comes from the UI's file dialog. The status line tells how it went
    void export_receipt(std::string_view sid, const paths::fs::path& destination);
    void import_receipt(const paths::fs::path& source);

    // For State::updated_terms. True only with both boxes ticked; closing the question is false
    void answer_terms(bool accepted);

    // The user closes the page. True: hide it now, the session goes on for the next visit. False: it stops the recording or
    // pauses the upload first, the status says so, and the user closes again
    bool close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::contrib
