// The bug report page without its widgets (the logic of contributions/report_window.py). The UI shows state() and calls
// the actions
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "contrib/client.hpp"
#include "contrib/log_tail.hpp"
#include "contrib/notice.hpp"
#include "contrib/verification.hpp"
#include "core/config.hpp"

namespace etvr::contrib {

// The non-identifying setup summary added to reports: versions, OS, setup mode, tracker, model
std::string app_details(const Settings& settings);

// UI thread only. Encrypting and sending run on a worker thread, which reports back through ui_thread::post
class ReportSession {
public:
    struct Sent {
        std::string id;  // the page shows the first 8 characters and copies all of it
        std::string title, text;
    };

    struct State {
        bool busy = false;     // loading the notice, or sending
        bool sending = false;

        // Input. Read only here: use the setters
        std::string description;  // starts as bug_report.description_template
        bool include_log = true, include_previous = false, include_details = true;
        bool agree = false, agree_transfer = false;

        std::string status;              // the footer: errors and live progress. "" hides it
        std::vector<NoticeLine> notice;  // without its title. One line of text until the service sent it
        std::optional<double> progress;  // 0..1 while sending; nullopt: not known, or not sending
        std::optional<Sent> sent;        // shown in place of the form
    };

    struct Options {
        ContributionClient::Options client;    // an empty directory means issue_home() here
        std::function<std::string()> details;  // app_details() of the settings. Empty: none. Called in send(), on the UI thread
        Verifier verify;                       // empty: verify_in_app
    };

    // Touches no file: the private folder is made by the first operation, on the worker thread. Starts loading the notice.
    // on_change: the state has changed outside a call of the UI's, e.g. to redraw
    explicit ReportSession(Options options = {}, std::function<void()> on_change = {});
    // Pauses a running operation and waits for its thread. Requests end at once
    ~ReportSession();
    ReportSession(const ReportSession&) = delete;

    const State& state() const;

    // Ignored while busy
    void set_description(std::string text);
    void set_include_log(bool on);
    void set_include_previous(bool on);
    void set_include_details(bool on);
    void set_agree(bool on);
    void set_agree_transfer(bool on);

    // The page opens: asks for the notice again if there is none yet
    void show();
    bool can_send() const;
    std::string send_hint() const;  // what the user still has to do, or ""
    // Clears both consents. An unchanged report that failed before is resumed; an edited one replaces it
    void send();
    void new_report();  // from the sent page back to an empty form
    // The user closes the page. True: hide it now. False: a running operation stops first, the status says so
    bool close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr::contrib
