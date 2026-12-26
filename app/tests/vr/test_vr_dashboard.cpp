// The SteamVR dashboard panel and the gaze marker
#include <algorithm>
#include <cmath>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "doctest.h"
#include "fake_openvr.hpp"
#include "vr/vr_dashboard.hpp"

using namespace etvr;
using namespace etvr::dashboard;

namespace {

const std::string kGame = "steam.app.823500";

PanelState panel(bool enabled = false, const std::string& mode = "balanced") {
    PanelState state;
    state.game = "Current game: Half-Life: Alyx";
    state.dfr_available = true;
    state.dfr_enabled = enabled;
    state.dfr_mode = mode;
    state.dfr_key = kGame;
    return state;
}

std::vector<std::string> names(const std::vector<Button>& buttons) {
    std::vector<std::string> all;
    for (const Button& button : buttons) all.push_back(button.name);
    return all;
}

const Button& find(const std::vector<Button>& buttons, const std::string& name, const std::string& value = "") {
    for (const Button& button : buttons) {
        if (button.name == name && (value.empty() || std::get<std::string>(button.value) == value)) return button;
    }
    throw std::runtime_error("no button " + name);
}

// The middle of a button; SteamVR's mouse counts from the bottom left
std::pair<float, float> click(const PanelState& state, const std::string& name, const std::string& value = "") {
    const Rect rect = find(layout(state), name, value).rect;
    return {(rect.left + rect.right) / 2.0f, kHeight - (rect.top + rect.bottom) / 2.0f};
}

bool same(const cv::Mat& a, const cv::Mat& b) { return a.size() == b.size() && cv::norm(a, b, cv::NORM_INF) == 0; }

gaze_shm::GazeSample sample(gaze_shm::Direction direction, uint32_t count = 1, bool valid = true) {
    gaze_shm::GazeSample out;
    out.sample_count = count;
    out.eyes.fill({direction, 1, 1, valid ? gaze_shm::kFlagGazeValid : 0});
    return out;
}

}  // namespace

TEST_CASE("the panel's buttons follow the foveated rendering state") {
    const auto off = layout(panel());
    CHECK(names(off) == std::vector<std::string>{"recalibrate", "recenter", "gaze_marker", "dfr_enabled", "dfr_mode", "dfr_mode",
                                                    "dfr_mode", "dfr_mode"});
    CHECK(find(off, "dfr_enabled").enabled);
    CHECK_FALSE(find(off, "dfr_enabled").active);
    CHECK(std::get<bool>(find(off, "dfr_enabled").value));  // a click turns it on
    CHECK_FALSE(find(off, "dfr_mode", "maximum").enabled);  // quality only while on

    PanelState state = panel(true, "minimum");
    state.qualities = {"maximum", "balanced", "minimum"};
    const auto on = layout(state);
    CHECK_FALSE(std::get<bool>(find(on, "dfr_enabled").value));
    CHECK(find(on, "dfr_mode", "minimum").active);
    CHECK_FALSE(find(on, "dfr_mode", "maximum").active);
    CHECK(std::count_if(on.begin(), on.end(), [](const Button& b) { return b.name == "dfr_mode"; }) == 3);

    state.dfr_available = false;
    for (const Button& button : layout(state)) CHECK(button.enabled == !button.name.starts_with("dfr_"));
    state.dfr_supported = false;
    CHECK(names(layout(state)) == std::vector<std::string>{"recalibrate", "recenter", "gaze_marker"});
}

TEST_CASE("the refine button clears a stored refinement") {
    PanelState state = panel();
    state.refine_refined = true;
    CHECK(names(layout(state))[2] == "gaze_marker");
    state.refine_available = true;
    CHECK(names(layout(state))[2] == "refine");
    CHECK(find(layout(state), "refine").label == default_labels().at("refine_clear"));
    state.refine_refined = false;
    CHECK(find(layout(state), "refine").label == default_labels().at("refine"));
}

TEST_CASE("the panel's buttons stay apart and inside it") {
    PanelState state = panel(true);
    state.refine_available = true;
    const auto buttons = layout(state);
    CHECK(buttons.size() == 9);
    for (size_t i = 0; i < buttons.size(); ++i) {
        const Rect a = buttons[i].rect;
        CHECK((0 <= a.left && a.left < a.right && a.right <= kWidth && 0 <= a.top && a.top < a.bottom && a.bottom <= kHeight));
        for (size_t j = i + 1; j < buttons.size(); ++j) {
            const Rect b = buttons[j].rect;
            CHECK((a.right <= b.left || b.right <= a.left || a.bottom <= b.top || b.bottom <= a.top));
        }
    }
}

TEST_CASE("the panel's state survives the way to the companion, and junk in it keeps the defaults") {
    PanelState state = panel(true, "minimum");
    state.labels = {{"calibrate", "\xE6\xA0\xA1\xE5\x87\x86"}};
    state.note = "why";
    state.dfr_supported = false;
    state.qualities = {"maximum"};
    state.refine_available = state.refine_refined = true;
    CHECK(panel_state_from_json(Json::parse(to_json(state).dump())) == state);
    // As the Python app sends it
    CHECK(to_json(state)["dfr"] == Json{{"available", true}, {"enabled", true}, {"mode", "minimum"}, {"key", kGame}});
    CHECK(to_json(state)["refine"] == Json{{"available", true}, {"refined", true}});
    CHECK(panel_state_from_json(Json::parse(R"({"labels":[1],"game":5,"note":null,"qualities":"x","refine":null,"dfr":[true]})")) == PanelState());
    CHECK(panel_state_from_json(3) == PanelState());
}

TEST_CASE("long labels break in two lines when that allows a larger font") {
    CHECK(wrap_text("Recenter", 60, 390, 156).text == "Recenter");
    for (const std::string text : {"Refine Expressions", "Guarda dritto davanti a te", "Ausdr\xC3\xBC" "cke verfeinern"}) {
        CAPTURE(text);
        const FittedText fitted = wrap_text(text, 60, 390, 156);
        CHECK(std::count(fitted.text.begin(), fitted.text.end(), '\n') == 1);
        CHECK(fitted.size > fit_text(text, 60, 390).size);
        const cv::Size size = measure_text(fitted.text, fitted.size);
        CHECK(size.width <= 390);
        CHECK(size.height <= 156);
    }
    // Japanese and Chinese break without spaces, but not before a small or long sound mark
    const std::string calibration = "\xE3\x82\xAD\xE3\x83\xA3\xE3\x83\xAA\xE3\x83\x96\xE3\x83\xAC\xE3\x83\xBC\xE3\x82\xB7\xE3\x83\xA7\xE3\x83\xB3";
    const auto broken = two_lines(calibration);
    REQUIRE_FALSE(broken.empty());
    CHECK(broken[0] == calibration.substr(0, 12) + "\n" + calibration.substr(12));
    for (const std::string& lines : broken) {
        const std::string next = lines.substr(lines.find('\n') + 1, 3);
        CHECK((next != "\xE3\x83\xBC" && next != "\xE3\x83\xA3" && next != "\xE3\x83\xA7"));
    }
    CHECK(two_lines("Blickmarker").empty());
}

TEST_CASE("the panel, its icon and the marker are drawn") {
    const cv::Mat plain = render({});
    CHECK(plain.size() == cv::Size(kWidth, kHeight));
    CHECK(plain.type() == CV_8UC4);
    std::vector<cv::Mat> channels;
    cv::split(plain, channels);
    CHECK(cv::countNonZero(channels[3] != 255) == 0);
    CHECK_FALSE(same(render(panel()), plain));
    CHECK_FALSE(same(render(panel(true)), render(panel())));

    const cv::Mat icon = render_icon(), marker = render_marker();
    CHECK(icon.size() == cv::Size(kIconSize, kIconSize));
    CHECK(icon.at<cv::Vec4b>(0, 0)[3] == 0);  // the tile's round corner
    CHECK(icon.at<cv::Vec4b>(kIconSize / 2, 4)[3] == 255);
    CHECK(marker.at<cv::Vec4b>(kMarkerSize / 2, kMarkerSize / 2)[3] == 255);
    CHECK(marker.at<cv::Vec4b>(0, 0)[3] == 0);
    CHECK(marker.at<cv::Vec4b>(kMarkerSize / 2, kMarkerSize * 3 / 10)[3] == 0);  // between the dot and the ring
    CHECK_THROWS_AS(logo_tile("missing.png", 64), std::runtime_error);
}

TEST_CASE("the marker sits along the gaze and faces the eyes") {
    CHECK(marker_transform({0, 0, -1}, 2) == std::array<std::array<double, 4>, 3>{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -2}}});
    for (const gaze_shm::Direction direction : {gaze_shm::Direction{0.6, 0, -0.8}, {0.48, 0.6, -0.64}, {0, -0.6, -0.8}}) {
        const auto m = marker_transform(direction, 1.5);
        for (int row = 0; row < 3; ++row) {
            CHECK(m[row][2] == doctest::Approx(-direction[row]));
            CHECK(m[row][3] == doctest::Approx(1.5 * direction[row]));
        }
        CHECK(m[1][1] > 0);  // upright
        for (int a = 0; a < 3; ++a) {  // orthonormal: the ring is not skewed
            for (int b = 0; b < 3; ++b) CHECK(std::abs(m[0][a] * m[0][b] + m[1][a] * m[1][b] + m[2][a] * m[2][b] - (a == b)) < 1e-12);
        }
    }
}

TEST_CASE("only a valid forward gaze has a direction") {
    CHECK_FALSE(gaze_direction(std::nullopt));
    CHECK_FALSE(gaze_direction(sample({0, 0, -1}, 1, false)));
    CHECK_FALSE(gaze_direction(sample({0, 0, 1})));
    CHECK(*gaze_direction(sample({0, 0, -2})) == gaze_shm::Direction{0, 0, -1});
    gaze_shm::GazeSample one = sample({0, 0, -1});
    one.eyes[gaze_shm::kCombined].flags = one.eyes[gaze_shm::kLeft].flags = 0;
    one.eyes[gaze_shm::kRight].direction = {0.6, 0, -0.8};
    CHECK((*gaze_direction(one))[0] == doctest::Approx(0.6));  // the eye that is left
}

TEST_CASE("the marker follows fresh gaze and hides when it stops") {
    FakeOverlays overlays;
    double now = 0;
    gaze_shm::GazeSample current = sample({0, 0, -1});
    GazeMarker marker(overlays, [&] { return current; }, [&] { return now; });
    marker.update();
    CHECK(overlays.shown == std::vector<bool>{true});
    CHECK(overlays.transforms.back()[2][3] == doctest::Approx(-kMarkerDistanceM));
    now = 0.2;
    marker.update();
    CHECK(overlays.shown == std::vector<bool>{true});
    now = 2;
    marker.update();
    CHECK(overlays.shown == std::vector<bool>{true, false});  // the app stopped publishing
    current = sample({0, 0, -1}, 2, false);
    marker.update();
    CHECK(overlays.shown == std::vector<bool>{true, false});  // eyes closed
    current = sample({0.1, 0, -1}, 3);
    marker.update();
    CHECK(overlays.shown == std::vector<bool>{true, false, true});
}

TEST_CASE("the panel redraws only on a change and reports clicks") {
    FakeOverlays overlays;
    std::vector<Json> sent;
    PanelState state = panel(true);
    {
        Dashboard dashboard(overlays, [&](const Json& message) { sent.push_back(message); }, [] { return sample({0, 0, -1}); });
        CHECK(overlays.mouse_scale == std::pair(float(kWidth), float(kHeight)));
        CHECK(overlays.images_of(FakeOverlays::kThumbnail) == 1);
        dashboard.set_state(state);
        overlays.clicks = {click(state, "recalibrate"), {5.0f, kHeight - 5.0f}, click(state, "dfr_mode", "maximum"), click(state, "dfr_enabled")};
        dashboard.poll();
        const std::vector<Json> expected = {{{"type", "action"}, {"name", "recalibrate"}},
                                            {{"type", "action"}, {"name", "dfr_mode"}, {"key", kGame}, {"value", "maximum"}},
                                            {{"type", "action"}, {"name", "dfr_enabled"}, {"key", kGame}, {"value", false}}};
        CHECK(sent == expected);
        dashboard.poll();
        CHECK(overlays.images_of(FakeOverlays::kPanel) == 1);

        state.dfr_available = false;
        dashboard.set_state(state);
        overlays.clicks = {click(state, "dfr_enabled")};  // greyed out now
        dashboard.poll();
        CHECK(sent.size() == 3);
        CHECK(overlays.images_of(FakeOverlays::kPanel) == 2);

        // The marker is the panel's own business
        overlays.clicks = {click(state, "gaze_marker")};
        dashboard.poll();
        CHECK(dashboard.marker_on());
        CHECK(find(layout(dashboard.view()), "gaze_marker").active);
        CHECK(overlays.shown == std::vector<bool>{true});
        CHECK(overlays.images_of(FakeOverlays::kPanel) == 3);
        overlays.clicks = {click(state, "gaze_marker")};
        dashboard.poll();
        CHECK_FALSE(dashboard.marker_on());
        CHECK(overlays.destroyed == std::vector<uint64_t>{FakeOverlays::kMarker});
        CHECK(sent.size() == 3);
    }
    CHECK(overlays.destroyed.back() == FakeOverlays::kPanel);
}

TEST_CASE("recenter leaves time to look away from the button") {
    FakeOverlays overlays;
    double now = 10;
    std::vector<std::string> sent;
    const PanelState state = panel();
    Dashboard dashboard(overlays, [&](const Json& message) { sent.push_back(message["name"]); }, [] { return std::nullopt; }, [&] { return now; });
    dashboard.set_state(state);
    overlays.clicks = {click(state, "recenter")};
    dashboard.poll();
    CHECK(sent.empty());
    CHECK(find(layout(dashboard.view()), "recenter").active);
    CHECK(find(layout(dashboard.view()), "recenter").label == default_labels().at("recenter_wait"));
    now += kRecenterDelayS - 0.1;
    overlays.clicks = {click(state, "recenter")};  // pressed again: the same wait goes on
    dashboard.poll();
    CHECK(sent.empty());
    now += 0.2;
    dashboard.poll();
    dashboard.poll();
    CHECK(sent == std::vector<std::string>{"recenter"});
    CHECK_FALSE(find(layout(dashboard.view()), "recenter").active);
    // A calibration drops it: the eyes follow its dots
    overlays.clicks = {click(state, "recenter"), click(state, "recalibrate")};
    dashboard.poll();
    now += 10;
    dashboard.poll();
    CHECK(sent == std::vector<std::string>{"recenter", "recalibrate"});
}
