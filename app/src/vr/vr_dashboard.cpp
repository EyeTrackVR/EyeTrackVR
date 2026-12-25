#include "vr/vr_dashboard.hpp"

#include <algorithm>
#include <cmath>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>

#include "vr/gaze_selftest.hpp"
#include "vr/openvr_loader.hpp"
#include "vr/panel_text.hpp"

namespace etvr {
namespace dashboard {
namespace {

namespace fs = std::filesystem;
constexpr const char* kOverlayName = "EyeTrackVR";
constexpr const char* kQualityNames[] = {"maximum", "balanced", "minimum", "debug"};

// The app's dark theme (ui_theme.DARK); the headset has no light one
const Pixel kBackground{24, 23, 28, 255};
const Pixel kPanel{33, 31, 39, 255};
const Pixel kBorder{61, 58, 71, 255};
const Pixel kText{235, 233, 240, 255};
const Pixel kMuted{154, 152, 162, 255};
const Pixel kButton{42, 39, 49, 255};
const Pixel kActive{181, 160, 238, 255};
const Pixel kButtonDisabled{29, 28, 34, 255};
const Pixel kBorderDisabled{40, 38, 46, 255};
const Pixel kTextDisabled{82, 80, 86, 255};
constexpr int kScale = 2;  // drawn this many times larger, then scaled down

fs::path logo_path() { return paths::resource("assets/images/logo.png"); }

std::vector<Rect> row_of(int count, int top, int bottom) {
    constexpr int kLeft = 40, kGap = 16;
    std::vector<Rect> rects;
    const int width = count ? (kWidth - 2 * kLeft - kGap * (count - 1)) / count : 0;
    for (int i = 0; i < count; ++i) {
        const int left = kLeft + i * (width + kGap);
        rects.push_back({left, top, left + width, bottom});
    }
    return rects;
}

const std::string& label_of(const PanelState& state, const std::string& name) {
    const auto found = state.labels.find(name);
    return found != state.labels.end() ? found->second : default_labels().at(name);
}

Rect scaled(const Rect& r) { return {r.left * kScale, r.top * kScale, r.right * kScale, r.bottom * kScale}; }

// Corners of a radius at least half the size make a circle or a pill
void fill_round(cv::Mat& image, const Rect& r, int radius, const Pixel& color) {
    const float round = static_cast<float>(radius);
    for (int y = r.top; y < r.bottom; ++y) {
        auto* row = image.ptr<Pixel>(y);
        const float middle = static_cast<float>(y) + 0.5f;
        const float dy = std::max(static_cast<float>(r.top + radius) - middle, middle - static_cast<float>(r.bottom - radius));
        const int zone = dy > 0 ? radius : 0;
        for (int i = 0; i < zone; ++i) {
            const float dx = round - (static_cast<float>(i) + 0.5f);
            const float coverage = round + 0.5f - std::sqrt(dx * dx + dy * dy);
            mix(row[r.left + i], color, coverage);
            mix(row[r.right - 1 - i], color, coverage);
        }
        std::fill(row + r.left + zone, row + r.right - zone, color);
    }
}

void fill_round(cv::Mat& image, const Rect& r, int radius, const Pixel& fill, const Pixel& outline, int line) {
    fill_round(image, r, radius, outline);
    if (fill != outline) fill_round(image, {r.left + line, r.top + line, r.right - line, r.bottom - line}, radius - line, fill);
}

struct Colors {
    Pixel fill, outline, text;
};
Colors colors_of(const Button& button) {
    if (button.active) return {kActive, kActive, kBackground};
    if (button.enabled) return {kButton, kBorder, kText};
    return {kButtonDisabled, kBorderDisabled, kTextDisabled};
}

// The text's middle on a line at y
void draw_middle(cv::Mat& image, const PanelText& text, double x, double y, int size, const Pixel& color) {
    const TextBox box = text.box(size);
    text.draw(image, x, y - (box.top + box.bottom) / 2, size, color);
}

void draw_line(cv::Mat& image, const std::string& text, int y, int size, const Pixel& color) {
    if (text.empty()) return;
    const FittedText fitted = fit_text(text, size * kScale, 920 * kScale);
    PanelText(text).draw(image, 40 * kScale, y * kScale, fitted.size, color);
}

void draw_header(cv::Mat& image) {
    // Its tile has the page's colour, so only the mark shows
    static const cv::Mat mark = [] {
        try {
            return logo_tile(logo_path(), 64 * kScale, 0.04);
        } catch (const std::runtime_error&) {
            return cv::Mat();
        }
    }();
    if (!mark.empty()) {
        for (int y = 0; y < mark.rows; ++y) {
            const auto* from = mark.ptr<Pixel>(y);
            auto* to = image.ptr<Pixel>(20 * kScale + y) + 32 * kScale;
            for (int x = 0; x < mark.cols; ++x) mix(to[x], {from[x][0], from[x][1], from[x][2], 255}, static_cast<float>(from[x][3]) / 255.0f);
        }
    }
    draw_middle(image, PanelText(kOverlayName), (mark.empty() ? 40 : 108) * kScale, 52 * kScale, 40 * kScale, kText);
}

void draw_switch(cv::Mat& image, const Button& button) {
    const Rect r = scaled(button.rect);
    const int middle = (r.top + r.bottom) / 2, half = 30 * kScale, knob = 21 * kScale;
    const Rect track{r.left, middle - half, r.left + 116 * kScale, middle + half};
    const Colors colors = colors_of(button);
    fill_round(image, track, half, colors.fill, colors.outline, 2 * kScale);
    const int x = button.active ? track.right - half : track.left + half;
    fill_round(image, {x - knob, middle - knob, x + knob, middle + knob}, knob,
               button.active ? kBackground : button.enabled ? kMuted : kTextDisabled);
    const FittedText label = fit_text(button.label, 30 * kScale, r.right - track.right - 28 * kScale);
    draw_middle(image, PanelText(label.text), track.right + 20 * kScale, middle, label.size, button.enabled ? kText : kTextDisabled);
}

void draw_button(cv::Mat& image, const Button& button) {
    const Rect r = scaled(button.rect);
    const Colors colors = colors_of(button);
    fill_round(image, r, 16 * kScale, colors.fill, colors.outline, 2 * kScale);
    const FittedText label = wrap_text(button.label, 30 * kScale, r.right - r.left - 24 * kScale, r.bottom - r.top - 12 * kScale);
    const PanelText text(label.text);
    const TextBox box = text.box(label.size);
    draw_middle(image, text, (r.left + r.right - (box.left + box.right)) / 2, (r.top + r.bottom) / 2.0, label.size, colors.text);
}

void read(const Json& data, const char* name, std::string& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_string()) field = found->get<std::string>();
}
void read(const Json& data, const char* name, bool& field) {
    if (const auto found = data.find(name); found != data.end() && found->is_boolean()) field = found->get<bool>();
}

}  // namespace

const std::map<std::string, std::string>& default_labels() {
    static const std::map<std::string, std::string> labels = {
        {"calibrate", "Calibrate"},
        {"recenter", "Recenter"},
        {"recenter_wait", "Look straight ahead"},
        {"refine", "Refine Expressions"},
        {"refine_clear", "Clear Refinement"},
        {"gaze_marker", "Gaze marker"},
        {"dfr_title", "Foveated rendering"},
        {"dfr_on", "On for this game"},
        {"dfr_off", "Off for this game"},
        {"quality_maximum", "Maximum"},
        {"quality_balanced", "Balanced"},
        {"quality_minimum", "Minimum"},
        {"quality_debug", "Debug view"},
    };
    return labels;
}

Json to_json(const PanelState& state) {
    return {{"type", "state"},
            {"labels", state.labels},
            {"game", state.game},
            {"note", state.note},
            {"dfr_supported", state.dfr_supported},
            {"qualities", state.qualities},
            {"refine", {{"available", state.refine_available}, {"refined", state.refine_refined}}},
            {"dfr", {{"available", state.dfr_available}, {"enabled", state.dfr_enabled}, {"mode", state.dfr_mode}, {"key", state.dfr_key}}}};
}

PanelState panel_state_from_json(const Json& message) {
    PanelState state;
    if (!message.is_object()) return state;
    if (const auto labels = message.find("labels"); labels != message.end() && labels->is_object()) {
        for (const auto& [name, label] : labels->items()) {
            if (label.is_string()) state.labels[name] = label.get<std::string>();
        }
    }
    read(message, "game", state.game);
    read(message, "note", state.note);
    read(message, "dfr_supported", state.dfr_supported);
    if (const auto qualities = message.find("qualities"); qualities != message.end() && qualities->is_array()) {
        for (const auto& quality : *qualities) {
            if (quality.is_string()) state.qualities.push_back(quality.get<std::string>());
        }
    }
    if (const auto refine = message.find("refine"); refine != message.end() && refine->is_object()) {
        read(*refine, "available", state.refine_available);
        read(*refine, "refined", state.refine_refined);
    }
    if (const auto dfr = message.find("dfr"); dfr != message.end() && dfr->is_object()) {
        read(*dfr, "available", state.dfr_available);
        read(*dfr, "enabled", state.dfr_enabled);
        read(*dfr, "mode", state.dfr_mode);
        read(*dfr, "key", state.dfr_key);
    }
    return state;
}

std::vector<Button> layout(const PanelState& state) {
    const std::vector<Rect> top = row_of(state.refine_available ? 4 : 3, 100, 190);
    std::vector<Button> buttons;
    buttons.push_back({"recalibrate", top[0], label_of(state, "calibrate"), true, false, {}});
    buttons.push_back({"recenter", top[1], label_of(state, state.recentering ? "recenter_wait" : "recenter"), true, state.recentering, {}});
    if (state.refine_available) {
        buttons.push_back({"refine", top[2], label_of(state, state.refine_refined ? "refine_clear" : "refine"), true, false, {}});
    }
    buttons.push_back({"gaze_marker", top.back(), label_of(state, "gaze_marker"), true, state.marker, !state.marker});
    if (!state.dfr_supported) return buttons;

    const bool on = state.dfr_available && state.dfr_enabled;
    buttons.push_back({"dfr_enabled", {40, 350, 960, 430}, label_of(state, state.dfr_enabled ? "dfr_on" : "dfr_off"), state.dfr_available, on,
                       !state.dfr_enabled});
    std::vector<std::string> qualities;
    if (state.qualities.empty()) {
        qualities.assign(std::begin(kQualityNames), std::end(kQualityNames));
    } else {
        std::copy_if(state.qualities.begin(), state.qualities.end(), std::back_inserter(qualities), [](const std::string& quality) {
            return std::find(std::begin(kQualityNames), std::end(kQualityNames), quality) != std::end(kQualityNames);
        });
    }
    const std::vector<Rect> bottom = row_of(static_cast<int>(qualities.size()), 450, 520);
    for (size_t i = 0; i < qualities.size(); ++i) {
        const std::string& quality = qualities[i];
        buttons.push_back({"dfr_mode", bottom[i], label_of(state, "quality_" + quality), on, on && state.dfr_mode == quality, quality});
    }
    return buttons;
}

const Button* hit(const std::vector<Button>& buttons, double x, double y) {
    const auto found = std::find_if(buttons.begin(), buttons.end(), [&](const Button& button) {
        const Rect& r = button.rect;
        return button.enabled && r.left <= x && x < r.right && r.top <= y && y < r.bottom;
    });
    return found == buttons.end() ? nullptr : &*found;
}

Json action_for(const Button& button, const PanelState& state) {
    Json message = {{"type", "action"}, {"name", button.name}};
    if (button.name.rfind("dfr_", 0) == 0) {
        message["key"] = state.dfr_key;
        if (const auto* on = std::get_if<bool>(&button.value)) message["value"] = *on;
        if (const auto* text = std::get_if<std::string>(&button.value)) message["value"] = *text;
    }
    return message;
}

cv::Mat render(const PanelState& state) {
    cv::Mat image(kHeight * kScale, kWidth * kScale, CV_8UC4, cv::Scalar(kBackground));
    draw_header(image);
    if (state.dfr_supported) {
        fill_round(image, scaled({24, 222, kWidth - 24, kHeight - 20}), 22 * kScale, kPanel, kBorder, 2 * kScale);
        draw_line(image, label_of(state, "dfr_title"), 238, 30, kText);
        draw_line(image, state.game, 282, 24, kMuted);
        draw_line(image, state.note, 316, 20, kMuted);
    }
    for (const Button& button : layout(state)) button.name == "dfr_enabled" ? draw_switch(image, button) : draw_button(image, button);
    cv::Mat panel;
    cv::resize(image, panel, {kWidth, kHeight}, 0, 0, cv::INTER_AREA);
    return panel;
}

cv::Mat render_icon() { return logo_tile(logo_path(), kIconSize); }

cv::Mat render_marker() {
    const Pixel halo{kBackground[0], kBackground[1], kBackground[2], 190};
    constexpr float kCentre = kMarkerSize / 2.0f;
    const auto inside = [](float distance, float radius) { return std::clamp(radius - distance + 0.5f, 0.0f, 1.0f); };
    cv::Mat image = cv::Mat::zeros(kMarkerSize, kMarkerSize, CV_8UC4);
    for (int y = 0; y < kMarkerSize; ++y) {
        auto* row = image.ptr<Pixel>(y);
        for (int x = 0; x < kMarkerSize; ++x) {
            const float distance = std::hypot(static_cast<float>(x) + 0.5f - kCentre, static_cast<float>(y) + 0.5f - kCentre);
            mix(row[x], halo, inside(distance, 116) - inside(distance, 92));
            mix(row[x], kActive, inside(distance, 110) - inside(distance, 98));
            mix(row[x], halo, inside(distance, 18));
            mix(row[x], kActive, inside(distance, 12));
        }
    }
    return image;
}

cv::Mat logo_tile(const fs::path& logo, int size, double padding, double radius, const cv::Scalar& background) {
    std::string bytes;
    try {
        bytes = paths::read_file(logo);
    } catch (const fs::filesystem_error&) {
        // reported below
    }
    cv::Mat picture;
    if (!bytes.empty()) picture = cv::imdecode(cv::Mat(1, static_cast<int>(bytes.size()), CV_8U, bytes.data()), cv::IMREAD_COLOR);
    if (picture.empty()) throw std::runtime_error("can't read " + paths::to_utf8(logo));

    cv::Mat tile(size, size, CV_8UC4, background);
    fill_round(tile, {0, 0, size, size}, static_cast<int>(std::lround(size * radius)), kBackground);
    const int edge = static_cast<int>(std::lround(size * padding)), inner = size - 2 * edge;
    cv::resize(picture, picture, {inner, inner}, 0, 0, inner < picture.cols ? cv::INTER_AREA : cv::INTER_CUBIC);
    cv::Mat weight;
    cv::cvtColor(picture, weight, cv::COLOR_BGR2GRAY);
    // The logo's square is black: its pixels count by their brightness
    for (int y = 0; y < inner; ++y) {
        const auto* from = picture.ptr<cv::Vec3b>(y);
        const uchar* light = weight.ptr<uchar>(y);
        auto* to = tile.ptr<Pixel>(edge + y) + edge;
        for (int x = 0; x < inner; ++x) mix(to[x], {from[x][2], from[x][1], from[x][0], 255}, static_cast<float>(light[x]) / 255.0f);
    }
    return tile;
}

std::optional<gaze_shm::Direction> gaze_direction(const std::optional<gaze_shm::GazeSample>& sample) {
    if (!sample) return std::nullopt;
    const auto valid = [&](size_t eye) { return (sample->eyes[eye].flags & gaze_shm::kFlagGazeValid) != 0; };
    gaze_shm::Direction sum{};
    const auto add = [&](size_t eye) {
        for (size_t axis = 0; axis < 3; ++axis) sum[axis] += sample->eyes[eye].direction[axis];
    };
    if (valid(gaze_shm::kCombined)) {
        add(gaze_shm::kCombined);
    } else {
        for (const size_t eye : {gaze_shm::kLeft, gaze_shm::kRight}) {
            if (valid(eye)) add(eye);
        }
    }
    const double length = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
    if (!std::isfinite(length) || length < 1e-6 || sum[2] >= 0) return std::nullopt;  // none, nonsense, or looking backwards
    return gaze_shm::Direction{sum[0] / length, sum[1] / length, sum[2] / length};
}

std::array<std::array<double, 4>, 3> marker_transform(const gaze_shm::Direction& direction, double distance) {
    // Its +Z points back at the viewer, right is world up x back: never degenerate for a forward gaze
    const double bx = -direction[0], by = -direction[1], bz = -direction[2];
    double length = std::sqrt(bz * bz + bx * bx);
    if (length == 0) length = 1;
    const double rx = bz / length, rz = -bx / length;
    const double ux = by * rz, uy = bz * rx - bx * rz, uz = -by * rx;
    return {{{rx, ux, bx, direction[0] * distance}, {0, uy, by, direction[1] * distance}, {rz, uz, bz, direction[2] * distance}}};
}

}  // namespace dashboard

using namespace dashboard;

OwnedOverlay::~OwnedOverlay() {
    try {
        overlays_.destroy(handle_);
    } catch (const std::exception&) {
        // SteamVR is going away and takes it along
    }
}

GazeMarker::GazeMarker(OpenVrOverlays& overlays, ReadGaze read_gaze, std::function<double()> clock)
    : overlays_(overlays), read_gaze_(std::move(read_gaze)), clock_(std::move(clock)),
      ring_(overlays, overlays.create_overlay(kMarkerKey, "EyeTrackVR gaze marker")) {
    constexpr float kWidthM = 0.09f;  // about 3.5 degrees across
    if (!read_gaze_) read_gaze_ = [reader = std::make_shared<GazeBlockReader>()] { return reader->read(); };
    overlays_.set_width(ring_.get(), kWidthM);
    overlays_.set_image(ring_.get(), render_marker());
}

void GazeMarker::update() {
    const std::optional<gaze_shm::GazeSample> sample = read_gaze_();
    const double now = clock_();
    if (sample && sample->sample_count != count_) {
        count_ = sample->sample_count;
        changed_at_ = now;
    }
    const auto direction = now - changed_at_ <= kMarkerStaleS ? gaze_direction(sample) : std::nullopt;
    if (!direction) return show(false);
    OpenVrOverlays::Matrix34 matrix;
    const auto rows = marker_transform(*direction);
    for (size_t row = 0; row < 3; ++row) {
        for (size_t column = 0; column < 4; ++column) matrix[row][column] = static_cast<float>(rows[row][column]);
    }
    overlays_.set_head_transform(ring_.get(), matrix);
    show(true);
}

void GazeMarker::show(bool visible) {
    if (visible == visible_) return;
    overlays_.set_visible(ring_.get(), visible);
    visible_ = visible;
}

Dashboard::Dashboard(OpenVrOverlays& overlays, Emit emit, ReadGaze read_gaze, std::function<double()> clock)
    : overlays_(overlays), emit_(std::move(emit)), read_gaze_(std::move(read_gaze)), clock_(std::move(clock)),
      handles_(overlays.create_dashboard_overlay(kOverlayKey, kOverlayName)), panel_(overlays, handles_.first) {
    constexpr float kWidthM = 2.0f;
    overlays_.set_width(panel_.get(), kWidthM);
    overlays_.set_mouse_input(panel_.get(), static_cast<float>(kWidth), static_cast<float>(kHeight));
    try {
        overlays_.set_image(handles_.second, render_icon());
    } catch (const std::runtime_error&) {
        try {
            overlays_.set_image_file(handles_.second, logo_path());
        } catch (const OpenVrOverlayError&) {
            // the tab just shows its name
        }
    }
}

void Dashboard::set_state(PanelState state) { state_ = std::move(state); }

PanelState Dashboard::view() const {
    PanelState shown = state_;
    shown.marker = marker_on();
    shown.recentering = recenter_at_.has_value();
    return shown;
}

void Dashboard::poll() {
    OpenVrEvent event;
    while (overlays_.poll_event(panel_.get(), event)) {
        if (event.type != ::vr::VREvent_MouseButtonDown) continue;
        const PanelState shown = view();
        const std::vector<Button> buttons = layout(shown);
        const Button* button = hit(buttons, event.mouse_x, static_cast<double>(kHeight) - event.mouse_y);
        if (!button) continue;
        if (button->name == "gaze_marker") {
            set_marker(std::get<bool>(button->value));
        } else if (button->name == "recenter") {
            if (!recenter_at_) recenter_at_ = clock_() + kRecenterDelayS;
        } else {
            if (button->name == "recalibrate" || button->name == "refine") recenter_at_.reset();  // the eyes are about to follow its dots
            emit_(action_for(*button, shown));
        }
    }
    if (recenter_at_ && clock_() >= *recenter_at_) {
        recenter_at_.reset();
        emit_({{"type", "action"}, {"name", "recenter"}});
    }
    if (marker_) marker_->update();
    state_.marker = marker_on();
    state_.recentering = recenter_at_.has_value();
    if (state_ != drawn_) {
        overlays_.set_image(panel_.get(), render(state_));
        drawn_ = state_;
    }
}

void Dashboard::set_marker(bool on) {
    if (!on) {
        marker_.reset();
    } else if (!marker_) {
        marker_ = std::make_unique<GazeMarker>(overlays_, read_gaze_, clock_);
    }
}

}  // namespace etvr
