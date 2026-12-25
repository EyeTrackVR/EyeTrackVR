// EyeTrackVR's panel in the SteamVR dashboard and the gaze marker (ovr/vr_dashboard.py). Runs in the companion process of
// dfr_monitor.hpp; everything here belongs to its one thread, except the pure functions
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"
#include "osc/gaze_shared_memory.hpp"

namespace etvr {

class OpenVrOverlays;

namespace dashboard {

inline constexpr const char* kOverlayKey = "etvr.dashboard";
inline constexpr const char* kMarkerKey = "etvr.gaze_marker";
inline constexpr int kWidth = 1000, kHeight = 560;  // pixels
inline constexpr int kIconSize = 256, kMarkerSize = 256;
inline constexpr double kMarkerDistanceM = 1.5;
inline constexpr double kMarkerStaleS = 0.5;  // hidden when the app stops publishing for this long
// Pressing Recenter takes a look at the button; where the eyes point this much later becomes the centre
inline constexpr double kRecenterDelayS = 2.0;

// ---- What the panel shows

struct PanelState {
    std::map<std::string, std::string> labels;  // in the user's language; missing ones are default_labels()
    std::string game;                           // a whole line: "Game: Pavlov VR"
    std::string note;                           // why this game has no switch
    bool dfr_supported = true;                  // false: no foveated rendering part (injection is Windows-only)
    std::vector<std::string> qualities;         // dfr::Quality names to offer; empty: all
    bool refine_available = false;              // the expression refinement can run
    bool refine_refined = false;                // one is stored: the button clears it
    bool dfr_available = false;                 // a game is in front and its switch can be used
    bool dfr_enabled = false;
    std::string dfr_mode;
    std::string dfr_key;  // the game's SteamVR app key
    // Known only to the panel, not sent
    bool marker = false;
    bool recentering = false;

    bool operator==(const PanelState&) const = default;
};
// The {"type": "state", ...} message. Reading keeps the default for anything missing or of a wrong type
Json to_json(const PanelState& state);
PanelState panel_state_from_json(const Json& message);
const std::map<std::string, std::string>& default_labels();

struct Rect {
    int left = 0, top = 0, right = 0, bottom = 0;  // panel pixels from the top left
};
struct Button {
    std::string name;  // action: recalibrate, recenter, refine, gaze_marker, dfr_enabled, dfr_mode
    Rect rect;
    std::string label;
    bool enabled = true;
    bool active = false;
    std::variant<std::monostate, bool, std::string> value;  // what a click sets
};
std::vector<Button> layout(const PanelState& state);
// The enabled button under a panel pixel, nullptr without one. Points into buttons
const Button* hit(const std::vector<Button>& buttons, double x, double y);
// The {"type": "action", ...} message of a click
Json action_for(const Button& button, const PanelState& state);

// ---- Drawing. Images are CV_8UC4 in RGBA order

cv::Mat render(const PanelState& state);  // kWidth x kHeight, opaque
cv::Mat render_icon();                    // the tab's thumbnail. Throws std::runtime_error without the logo file
cv::Mat render_marker();                  // a ring with a dot, clear around it
// The logo on its rounded dark tile, clear corners (ui_theme.logo_tile). background: RGBA for the corners.
// Throws std::runtime_error when the picture can't be read
cv::Mat logo_tile(const paths::fs::path& logo, int size, double padding = 0.14, double radius = 0.24,
                  const cv::Scalar& background = {0, 0, 0, 0});

struct FittedText {
    std::string text;  // with "\n" when broken in two
    int size = 0;      // font size in pixels
};
// Ways to break a label in two, the most even first: at its spaces, or between characters of Japanese and Chinese
std::vector<std::string> two_lines(const std::string& text);
// The font files on this PC that suit a text, best first. render() takes the first one that has all its characters
std::vector<paths::fs::path> font_files(const std::string& text);
cv::Size measure_text(const std::string& text, int font_size);  // text may have two lines
// The largest font up to size, never below 13, that keeps a line inside max_width
FittedText fit_text(const std::string& text, int size, int max_width);
// fit_text(), or two lines when those allow a larger font
FittedText wrap_text(const std::string& text, int size, int max_width, int max_height);

// ---- Gaze marker

// Unit gaze direction from a sample (combined, else the valid eyes' average), nullopt without a usable forward one
std::optional<gaze_shm::Direction> gaze_direction(const std::optional<gaze_shm::GazeSample>& sample);
// Head-relative rows that put the marker distance metres along a unit direction, facing the eyes
std::array<std::array<double, 4>, 3> marker_transform(const gaze_shm::Direction& direction, double distance = kMarkerDistanceM);

}  // namespace dashboard

using ReadGaze = std::function<std::optional<gaze_shm::GazeSample>()>;

// Takes its overlay away at the end
class OwnedOverlay {
public:
    OwnedOverlay(OpenVrOverlays& overlays, uint64_t handle) : overlays_(overlays), handle_(handle) {}
    ~OwnedOverlay();
    OwnedOverlay(const OwnedOverlay&) = delete;
    OwnedOverlay& operator=(const OwnedOverlay&) = delete;
    uint64_t get() const { return handle_; }

private:
    OpenVrOverlays& overlays_;
    uint64_t handle_;
};

// A ring in the headset at the published gaze
class GazeMarker {
public:
    // overlays must outlive it. read_gaze empty: a GazeBlockReader of its own. Throws OpenVrOverlayError
    explicit GazeMarker(OpenVrOverlays& overlays, ReadGaze read_gaze = {}, std::function<double()> clock = now_s);

    // Moves the ring to the newest sample, or hides it without a fresh one. Throws OpenVrOverlayError
    void update();

private:
    void show(bool visible);

    OpenVrOverlays& overlays_;
    ReadGaze read_gaze_;
    std::function<double()> clock_;
    OwnedOverlay ring_;
    bool visible_ = false;
    std::optional<uint32_t> count_;
    double changed_at_ = -1e9;
};

// The panel's overlay
class Dashboard {
public:
    // Sends an action message to the app. What it throws passes through poll()
    using Emit = std::function<void(const Json& message)>;

    // overlays must outlive it. Throws OpenVrOverlayError
    Dashboard(OpenVrOverlays& overlays, Emit emit, ReadGaze read_gaze = {}, std::function<double()> clock = now_s);

    void set_state(dashboard::PanelState state);
    // Handles clicks, sends a due Recenter, moves the marker and redraws when what is shown changed (some 10 ms then).
    // Every 1/20 s, every 1/90 s while marker_on(). Throws OpenVrOverlayError
    void poll();
    bool marker_on() const { return marker_ != nullptr; }
    // The state drawn: set_state()'s with marker and recentering filled in
    dashboard::PanelState view() const;

private:
    void set_marker(bool on);

    OpenVrOverlays& overlays_;
    Emit emit_;
    ReadGaze read_gaze_;
    std::function<double()> clock_;
    std::pair<uint64_t, uint64_t> handles_;  // the panel and its tab's thumbnail
    OwnedOverlay panel_;
    dashboard::PanelState state_;
    std::unique_ptr<GazeMarker> marker_;
    std::optional<double> recenter_at_;  // when a pressed Recenter goes to the app
    std::optional<dashboard::PanelState> drawn_;
};

}  // namespace etvr
