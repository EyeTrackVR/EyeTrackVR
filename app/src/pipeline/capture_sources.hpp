// The camera sources the user can pick: their labels, the scan for them, and which one goes to which eye
// (the source handling of AppUI in eyetrackapp.py, and the Tk-free half of setup_wizard.py)
#pragma once
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "camera/camera_enum.hpp"
#include "core/config.hpp"
#include "core/eye.hpp"

namespace etvr {

// What a dropdown entry stands for, in the order found: label -> capture source text (AppUI._source_display_map)
class SourceMap {
public:
    using Entry = std::pair<std::string, std::string>;

    SourceMap() = default;
    SourceMap(std::initializer_list<Entry> entries);  // a later entry with the same label replaces the earlier one's source

    void set(std::string_view label, std::string_view source);  // a known label keeps its place
    const std::string* source_of(std::string_view label) const;
    const std::string* label_of(std::string_view source) const;  // the last one, when several have this source
    const std::vector<Entry>& entries() const { return entries_; }
    bool operator==(const SourceMap&) const = default;

private:
    std::vector<Entry> entries_;
};

// A typed or picked source field as the source to store. A label is looked up; surrounding blanks are dropped; digits are
// a camera index; an address over 5 characters without a scheme gets http://, except COM, /dev, uvc: and video files
CaptureSource normalize_camera_input(std::string_view field, const SourceMap& labels);

// ---- The scan ----

// What a scan found so far. nullopt: that search is still running (a failed one is empty)
struct ScanResults {
    std::optional<std::vector<UvcCamera>> uvc;
    std::optional<std::vector<std::string>> network;                         // Quests, then ETVR trackers found by mDNS
    std::optional<std::vector<std::pair<std::string, std::string>>> serial;  // (label, port)

    bool complete() const { return uvc && network && serial; }
};

struct SourceList {
    SourceMap map;                     // with the PSVR2 entries
    std::vector<std::string> choices;  // the dropdown: network, serial, webcams. Without the PSVR2 entries
};
// Same-named webcams are numbered. While the webcam search runs, those of `previous` stay
SourceList build_source_list(const ScanResults& found, const SourceMap& previous, const SourceMap& psvr2_entries);

// The searches of one scan. Each runs once per scan, on a thread of its own, and may block for some seconds.
// Exceptions count as nothing found
struct ScanSearches {
    std::function<std::vector<UvcCamera>()> uvc;
    std::function<std::vector<std::string>()> network;
    // skip: the configured sources. Probing a serial port in use would disturb it
    std::function<std::vector<std::pair<std::string, std::string>>(const std::vector<CaptureSource>& skip)> serial;

    static ScanSearches real();  // the camera module's. The webcam search ignores its cached list
};

// Runs scans in the background. Construct, start() and destroy on the UI thread
class SourceScanner {
public:
    // UI thread, after each search that ends. superseded: a newer scan was started, so the results are not to be shown
    using Update = std::function<void(const ScanResults& found, bool superseded)>;

    explicit SourceScanner(ScanSearches searches = ScanSearches::real());
    ~SourceScanner();  // waits for running searches. No Update runs any more
    SourceScanner(const SourceScanner&) = delete;

    // Returns at once. A scan already running goes on, superseded
    void start(std::vector<CaptureSource> skip_serial, Update on_update);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- Which source is which eye (setup wizard) ----

enum class SourceKind { Psvr2, Network, Serial, Uvc, Frame, Other };  // in the order the wizard lists them

struct FoundSource {
    std::string label;  // what the user sees
    std::string value;  // the capture source text
    SourceKind kind = SourceKind::Other;
    bool operator==(const FoundSource&) const = default;
};

SourceKind source_kind(std::string_view value);
std::vector<FoundSource> sources_from_scan(const SourceMap& map);  // sorted by kind, else as found. Empty labels are left out
// The side its name says (ETVR-Left.local), else nullopt
std::optional<EyeId> side_hint(const FoundSource& source);
// A short name for a stored source: the camera's name for uvc:Name@Address, psvr2::kLabel for the PSVR2's, else its text
std::string source_label(const CaptureSource& source);

struct Assignment {
    std::string left, right;  // capture source texts, "" for none
    bool sure = false;        // false: a guess the user should check
    bool operator==(const Assignment&) const = default;
};
// headset: a wizard choice, see app_mode
Assignment proposed_assignment(std::string_view headset, const std::vector<FoundSource>& sources);

// The wizard's headset choices are "etvr", "bigscreen", "psvr" and "frame". The main window's setup mode
// (gui_setup_mode) has no "psvr": that is "bigscreen" with the PSVR model
std::string_view app_mode(std::string_view headset);
std::string_view headset_model_variant(std::string_view headset);  // gui_model_variant; "" when the headset sets none

bool has_capture_source(const Config& config);
// At startup, before anything writes the source fields to the configuration
enum class FirstRun {
    None,      // the wizard was done
    MarkDone,  // an older setup with cameras: store gui_setup_wizard_done
    Open,      // a new user: open the wizard
};
FirstRun first_run_action(const Config& config);

}  // namespace etvr
