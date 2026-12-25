#include "next/smartcal_math.hpp"

#include <algorithm>
#include <cmath>
#include <locale>
#include <regex>
#include <sstream>

#include "core/log.hpp"
#include "next/next_model.hpp"

namespace etvr::smartcal {

namespace {

const log::Logger logger("next_smartcal");

constexpr double kPi = 3.14159265358979323846;
constexpr double kWarpClamp = 0.999;
constexpr double kMaxRawCentre = 0.6;
constexpr double kClampFactor = 2.0;
// A fit whose edge is reached a quarter of the way out leaves the eye pinned there
constexpr double kEarlyRadius = 0.25;
constexpr double kEarlyMax = 0.85;
constexpr double kCurveRadii[] = {0.5, 0.75, 1.0};
constexpr double kCurveSlack = 0.15;
constexpr int kRingPoints = 8;
const double kUndoKnee = std::sqrt(1.0 - 1.0 / kUndoMaxSlope);
const double kUndoKneeAtanh = std::atanh(kUndoKnee);

double tan_deg(double degrees) { return std::tan(degrees * (kPi / 180.0)); }

// NaN becomes hi, as in Python's max(lo, min(hi, v))
double clamp(double v, double lo, double hi) {
    const double low = v < hi ? v : hi;
    return low > lo ? low : lo;
}

cv::Point2d on_ring(cv::Point2d centre, int i, double radius) {
    const double angle = i * (2.0 * kPi / kRingPoints);
    return {centre.x + std::cos(angle) * radius, centre.y + std::sin(angle) * radius};
}

bool finite(cv::Point2d p) { return std::isfinite(p.x) && std::isfinite(p.y); }

struct Affine {
    double xx = 0.0, xy = 0.0, yx = 0.0, yy = 0.0;
    double bx = 0.0, by = 0.0;

    double det() const { return xx * yy - xy * yx; }
    bool finite() const {
        return std::isfinite(xx) && std::isfinite(xy) && std::isfinite(yx) && std::isfinite(yy) && smartcal::finite({bx, by});
    }
    cv::Point2d operator()(double x, double y) const { return {xx * x + xy * y + bx, yx * x + yy * y + by}; }
    // The input that gives (0, 0)
    std::optional<cv::Point2d> centre() const {
        const double d = det();
        if (!std::isfinite(d) || std::abs(d) < 1e-12) return std::nullopt;
        return cv::Point2d{(xy * by - yy * bx) / d, (yx * bx - xx * by) / d};
    }
};

// Splits a matrix into its rotating and its mirroring part. The singular values are the sum and difference of their sizes
struct Gains {
    double e, f, g, h;
    double turn, mirror;

    explicit Gains(const Affine& a)
        : e((a.xx + a.yy) / 2),
          f((a.xx - a.yy) / 2),
          g((a.yx + a.xy) / 2),
          h((a.yx - a.xy) / 2),
          turn(std::hypot(e, h)),
          mirror(std::hypot(f, g)) {}
    double high() const { return turn + mirror; }
    double low() const { return std::abs(turn - mirror); }
};

Affine affine_of(const Transform& t) { return {t.w[0], t.w[1], t.w[2], t.w[3], t.b[0], t.b[1]}; }

struct Saturations {
    double x = 0.0;
    double y = 0.0;
};
Saturations saturation_of(const Transform& t) { return t.w.size() > 7 ? Saturations{t.w[6], t.w[7]} : Saturations{}; }

std::optional<cv::Point2d> angle_raw_centre(const Transform& t) {
    const auto centre = affine_of(t).centre();
    if (!centre || !finite(*centre)) return std::nullopt;
    const Saturations s = saturation_of(t);
    return cv::Point2d{resaturate(centre->x, s.x), resaturate(centre->y, s.y)};
}

cv::Point2d apply_affine(const Affine& a, bool atanh, cv::Point2d raw) {
    if (atanh) raw = {std::atanh(clamp(raw.x, -kWarpClamp, kWarpClamp)), std::atanh(clamp(raw.y, -kWarpClamp, kWarpClamp))};
    return a(raw.x, raw.y);
}

bool affine_is_sane(const Affine& a, bool atanh) {
    if (!a.finite() || !(a.det() > 0.0)) return false;
    const Gains gains(a);
    if (gains.high() > kMaxGain * (1.0 + 1e-9) || gains.low() < kMinGain) return false;
    auto centre = a.centre();
    if (!centre) return false;
    if (atanh) centre = cv::Point2d{std::tanh(centre->x), std::tanh(centre->y)};
    if (!(std::hypot(centre->x, centre->y) <= kMaxRawCentre)) return false;
    for (int i = 0; i < kRingPoints; ++i) {
        const cv::Point2d out = apply_affine(a, atanh, on_ring(*centre, i, kEarlyRadius));
        if (!finite(out)) return false;
        if (std::hypot(clamp(out.x, -1.0, 1.0), clamp(out.y, -1.0, 1.0)) > kEarlyMax) return false;
    }
    return true;
}

// The two halves of an "angle" fit, below and above y0, in units of kAngleRef
std::pair<Affine, Affine> angle_pieces(const Transform& t) {
    const double k = 1.0 / kAngleRef;
    const auto& w = t.w;
    const Affine down{w[0] * k, w[1] * k, w[2] * k, w[3] * k, t.b[0] * k, t.b[1] * k};
    const Affine up{w[0] * k, w[1] * k, w[2] * k, w[5] * k, t.b[0] * k, (t.b[1] - (w[5] - w[3]) * w[4]) * k};
    return {down, up};
}

bool angle_fit_is_sane(const Transform& t) {
    if ((t.w.size() != 6 && t.w.size() != 8) || t.b.size() != 2) return false;
    const Saturations s = saturation_of(t);
    for (const double v : {s.x, s.y}) {
        if (v != 0.0 && !(v >= 0.5 && v <= 2.0)) return false;
    }
    const auto [down, up] = angle_pieces(t);
    if (!affine_is_sane(down, false) || !affine_is_sane(up, false)) return false;
    const auto centre = angle_raw_centre(t);
    if (!centre) return false;
    for (int i = 0; i < kRingPoints; ++i) {
        const cv::Point2d out = apply(t, on_ring(*centre, i, kEarlyRadius));
        if (!finite(out)) return false;
        if (std::hypot(clamp(out.x / kAngleRef, -1.0, 1.0), clamp(out.y / kAngleRef, -1.0, 1.0)) > kEarlyMax) return false;
    }
    return true;
}

// The matrix with its gain held to kMaxGain. nullopt when there is nothing to clamp, or too much
std::optional<Affine> clamp_affine(const Affine& a) {
    if (!a.finite() || !(a.det() > 0.0)) return std::nullopt;
    const Gains gains(a);
    if (!(gains.high() > kMaxGain && gains.high() <= kMaxGain * kClampFactor)) return std::nullopt;
    const auto centre = a.centre();
    if (!centre) return std::nullopt;
    const double low = std::min(gains.low(), kMaxGain);
    const double turn = (kMaxGain + low) / 2 / gains.turn;
    const double mirror = gains.mirror > 0.0 ? (kMaxGain - low) / 2 / gains.mirror : 0.0;
    Affine out;
    out.xx = gains.e * turn + gains.f * mirror;
    out.xy = gains.g * mirror - gains.h * turn;
    out.yx = gains.g * mirror + gains.h * turn;
    out.yy = gains.e * turn - gains.f * mirror;
    out.bx = -(out.xx * centre->x + out.xy * centre->y);
    out.by = -(out.yx * centre->x + out.yy * centre->y);
    return out;
}

double limit_tan(double degrees) { return tan_deg(clamp(degrees, 1.0, 89.0)); }

double pitch_limit(double y, const Settings& settings) {
    return y >= 0.0 ? settings.gui_gaze_pitch_up_deg : settings.gui_gaze_pitch_down_deg;
}

double number(const std::string& text) {
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    double value = 0.0;
    stream >> value;
    return value;
}

void clear_parts(CameraConfig& camera) {
    camera.next_smartcal_w.reset();
    camera.next_smartcal_b.reset();
    camera.next_smartcal_warp.reset();
    camera.next_smartcal_gaze_space.reset();
    camera.next_smartcal_lid_neutral.reset();
    camera.next_smartcal_brow_neutral.reset();
}

}  // namespace

// ---- The gaze fit ----

cv::Point2d apply(const Transform& t, cv::Point2d raw) {
    const Affine a = affine_of(t);
    if (t.warp != kSpaceAngle) return apply_affine(a, t.warp == kWarpAtanh, raw);
    const Saturations s = saturation_of(t);
    const double y = desaturate(raw.y, s.y);
    cv::Point2d out = a(desaturate(raw.x, s.x), y);
    out.y += (t.w[5] - t.w[3]) * std::max(y - t.w[4], 0.0);
    return out;
}

cv::Point2d gaze(const Transform& t, cv::Point2d raw, const Settings& settings) {
    const cv::Point2d out = apply(t, raw);
    return t.warp == kSpaceAngle ? tangents_to_gaze(out, settings) : out;
}

bool transform_is_sane(const Transform& t) {
    if (t.warp == kSpaceAngle) return angle_fit_is_sane(t);
    return t.w.size() == 4 && t.b.size() == 2 && affine_is_sane(affine_of(t), t.warp == kWarpAtanh);
}

bool curve_stays_in_bounds(const Transform& t) {
    const Saturations s = saturation_of(t);
    if (s.x == 0.0 && s.y == 0.0) return true;
    const auto centre = angle_raw_centre(t);
    if (!centre) return false;
    for (const double radius : kCurveRadii) {
        for (int i = 0; i < kRingPoints; ++i) {
            cv::Point2d raw = on_ring(*centre, i, radius);
            raw = {clamp(raw.x, -1.0, 1.0), clamp(raw.y, -1.0, 1.0)};
            const double limit = kMaxGain * std::hypot(raw.x - centre->x, raw.y - centre->y) + kCurveSlack;
            const cv::Point2d out = apply(t, raw);
            if (!finite(out) || std::hypot(out.x, out.y) / kAngleRef > limit) return false;
        }
    }
    return true;
}

bool new_fit_is_sane(const Transform& t) { return transform_is_sane(t) && curve_stays_in_bounds(t); }

Clamped clamp_transform(const Transform& t) {
    const auto clamped = clamp_affine(affine_of(t));
    if (!clamped) return {t, false};
    return {{{clamped->xx, clamped->xy, clamped->yx, clamped->yy}, {clamped->bx, clamped->by}, t.warp}, true};
}

Clamped clamp_angle_transform(const Transform& t) {
    const Affine down = angle_pieces(t).first;
    const auto clamped = clamp_affine(down);
    double up = t.w[5] / kAngleRef;
    const bool up_clamped = up > kMaxGain && up <= kMaxGain * kClampFactor;
    if (!clamped && !up_clamped) return {t, false};
    if (up_clamped) up = kMaxGain;
    const Affine a = clamped.value_or(down);
    const double r = kAngleRef;
    Transform out{{a.xx * r, a.xy * r, a.yx * r, a.yy * r, t.w[4], up * r}, {a.bx * r, a.by * r}, t.warp};
    out.w.insert(out.w.end(), t.w.begin() + 6, t.w.end());
    return {std::move(out), true};
}

double desaturate(double v, double saturation) {
    if (saturation <= 0.0) return v;
    const double u = v / saturation;
    if (std::abs(u) <= kUndoKnee) return std::atanh(u);
    return std::copysign(kUndoKneeAtanh + (std::abs(u) - kUndoKnee) * kUndoMaxSlope, u);
}

double resaturate(double v, double saturation) {
    if (saturation <= 0.0) return v;
    if (std::abs(v) <= kUndoKneeAtanh) return saturation * std::tanh(v);
    return std::copysign(saturation * (kUndoKnee + (std::abs(v) - kUndoKneeAtanh) / kUndoMaxSlope), v);
}

// ---- Tangents ----

cv::Point2d tangents_to_gaze(cv::Point2d tangents, const Settings& settings) {
    return {tangents.x / limit_tan(settings.gui_gaze_yaw_max_deg), tangents.y / limit_tan(pitch_limit(tangents.y, settings))};
}

cv::Point2d gaze_to_tangents(cv::Point2d gaze, const Settings& settings) {
    return {gaze.x * limit_tan(settings.gui_gaze_yaw_max_deg), gaze.y * limit_tan(pitch_limit(gaze.y, settings))};
}

cv::Point2d model_gaze_to_tangents(cv::Point2d raw, const Settings& settings) {
    const GazeRangeDeg range = model_gaze_range_deg(settings);
    return {raw.x * tan_deg(range.yaw), raw.y * tan_deg(raw.y >= 0.0 ? range.up : range.down)};
}

cv::Point2d current_gaze_tangents(const std::optional<Transform>& fit, cv::Point2d raw, const Settings& settings) {
    if (!fit) return model_gaze_to_tangents(raw, settings);
    const cv::Point2d out = apply(*fit, raw);
    return fit->warp == kSpaceAngle ? out : gaze_to_tangents(out, settings);
}

// ---- Lids and brows ----

double neutral_apply(double value, std::optional<double> neutral, double target) {
    if (!neutral || !(*neutral > 0.0 && *neutral < 1.0)) return value;
    const double n = *neutral;
    const double v = clamp(value, 0.0, 1.0);
    if (v <= n) return target * (v / n);
    return target + (1.0 - target) * ((v - n) / (1.0 - n));
}

// ---- What is stored per eye ----

Calibration stored_calibration(const CameraConfig& camera) {
    Calibration out;
    if (camera.next_smartcal_w && camera.next_smartcal_b) {
        out.fit = Transform{*camera.next_smartcal_w, *camera.next_smartcal_b, camera.next_smartcal_warp.value_or("")};
    }
    out.gaze_space = camera.next_smartcal_gaze_space;
    out.lid_neutral = camera.next_smartcal_lid_neutral;
    out.brow_neutral = camera.next_smartcal_brow_neutral;
    return out;
}

Calibration calibration_for_model(const CameraConfig& camera, std::string_view model, EyeId eye) {
    if (camera.next_smartcal_model == model) return stored_calibration(camera);
    if (camera.next_smartcal_w || camera.next_smartcal_b || camera.next_smartcal_warp || camera.next_smartcal_gaze_space ||
        camera.next_smartcal_lid_neutral || camera.next_smartcal_brow_neutral) {
        const std::string made_on = camera.next_smartcal_model.value_or("");
        logger.warning(
            "NEXT smart cal (eye {}): the stored calibration was made on {} and the model running now is {}, so it is off. "
            "Run NEXT Smart Calib on this model.",
            static_cast<int>(eye), made_on.empty() ? "an earlier model" : made_on, model);
    }
    return {};
}

void claim_for_model(CameraConfig& camera, const std::optional<std::string>& model) {
    if (!model || camera.next_smartcal_model == model) return;
    clear_parts(camera);
    camera.next_smartcal_model = model;
}

void store_fit(CameraConfig& camera, const Transform& fit, std::string_view gaze_space) {
    camera.next_smartcal_w = fit.w;
    camera.next_smartcal_b = fit.b;
    camera.next_smartcal_warp = fit.warp.empty() ? std::nullopt : std::optional(fit.warp);
    camera.next_smartcal_gaze_space = std::string(gaze_space);
}

void clear_calibration(CameraConfig& camera) {
    clear_parts(camera);
    camera.next_smartcal_model.reset();
}

// ---- The dots ----

std::optional<OverlayGazeRange> parse_overlay_gaze_range(std::string_view log_text) {
    static constexpr std::string_view kMarker = "Gaze range";
    // The degree signs may be garbled, so they are only skipped
    static const std::regex pattern = [] {
        const std::string num = R"((-?\d+(?:\.\d+)?(?:e[-+]?\d+)?))";
        return std::regex("Gaze range.*? m \\(" + num + R"([^\s)]* elev\).*? m \([^\d)-]*)" + num + R"([^\s)]*\) x .*? m \()" + num +
                          R"([^\s.\d]*\.\.)" + num + R"([^\s)]* elev\))");
    }();
    constexpr size_t kNone = std::string_view::npos;
    for (size_t at = log_text.rfind(kMarker); at != kNone; at = at > 0 ? log_text.rfind(kMarker, at - 1) : kNone) {
        const std::string line(log_text.substr(at, log_text.find('\n', at) - at));
        std::smatch match;
        if (!std::regex_search(line, match, pattern, std::regex_constants::match_continuous)) continue;
        const OverlayGazeRange range{number(match.str(2)), number(match.str(3)), number(match.str(4)), number(match.str(1))};
        if (!(range.yaw >= 5.0 && range.yaw <= 89.0 && range.bottom < range.centre && range.centre < range.top && range.bottom >= -89.0 &&
              range.top <= 89.0)) {
            return std::nullopt;
        }
        return range;
    }
    return std::nullopt;
}

const std::array<cv::Point2d, 18>& default_dots() {
    // The centre, a ring of small angles, then the extremes
    static const std::array<cv::Point2d, 18> dots = {{{0.0, 0.0},
                                                      {-0.475, 0.0},
                                                      {-0.35, 0.35},
                                                      {0.0, 0.475},
                                                      {0.35, 0.35},
                                                      {0.475, 0.0},
                                                      {0.35, -0.35},
                                                      {0.0, -0.475},
                                                      {-0.35, -0.35},
                                                      {-0.95, 0.0},
                                                      {0.0, 0.95},
                                                      {0.95, 0.0},
                                                      {0.0, -0.95},
                                                      {-0.4, 0.9},
                                                      {0.4, 0.9},
                                                      {0.4, -0.9},
                                                      {-0.4, -0.9},
                                                      {0.0, 0.0}}};
    return dots;
}

std::vector<cv::Point2d> dot_tangents(const OverlayGazeRange& range, Layout layout) {
    const double x = tan_deg(range.yaw);
    const double centre = tan_deg(range.centre);
    const double up = tan_deg(range.top) - centre;
    const double down = centre - tan_deg(range.bottom);
    std::vector<cv::Point2d> out;
    out.reserve(layout.size());
    for (const cv::Point2d& dot : layout) out.emplace_back(dot.x * x, centre + dot.y * (dot.y >= 0.0 ? up : down));
    return out;
}

}  // namespace etvr::smartcal
