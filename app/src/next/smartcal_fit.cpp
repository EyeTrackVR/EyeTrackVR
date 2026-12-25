#include "next/smartcal_fit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>

#include <fmt/ranges.h>

#include "core/clock.hpp"
#include "core/log.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_model.hpp"
#include "next/refinement_math.hpp"

namespace etvr::smartcal {

namespace {

const log::Logger logger("next_smartcal");

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegrees = 180.0 / kPi;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNan = std::numeric_limits<double>::quiet_NaN();

constexpr size_t kMinSamplesPerDot = 5;
constexpr double kCentreWeight = 6.0;
// The ceilings the model output may be read to have, per axis, besides none
constexpr double kSaturations[] = {0.0, 1.2, 1.0, 0.9, 0.85, 0.8};
constexpr double kCurveMargin = 0.95;  // a curve must beat the straight fit by this
constexpr double kOutlierMinDeg = 5.0;
constexpr double kOutlierRatio = 3.0;
constexpr size_t kMaxDropped = 3;
constexpr double kMaxResidualDeg = 12.0;
constexpr double kMinRawSpread = 0.10;
constexpr int kMinSideDots = 2;

constexpr size_t kBasicMinDots = 4;
constexpr double kBasicScaleMargin = 0.9;
constexpr double kBasicSignalRatio = 0.7;
constexpr double kBasicMaxHeldoutDeg = 15.0;
constexpr double kBasicMinScale = 0.25;
constexpr int kBasicBackoffSteps = 12;
constexpr double kBasicMaxBias = 0.30;
// How far the scales for up and down may differ: a larger one also enlarges the jitter on that side
constexpr double kBasicMaxSideRatio = 2.0;

constexpr double kLidNeutralMin = 0.15;
constexpr double kLidNeutralMax = 0.98;
constexpr double kBrowNeutralMin = 0.05;
constexpr double kBrowNeutralMax = 0.95;
constexpr size_t kMinNeutralSamples = 30;

struct Dot {
    int id = 0;
    cv::Point2d raw;
    cv::Point2d tangent;  // where it was
    double height = 0.0;  // its y in the layout
    bool centre = false;
};
using Dots = std::vector<Dot>;  // by id

Dots collect(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout) {
    Dots dots;
    dots.reserve(medians.size());
    for (const auto& [id, raw] : medians) {
        const cv::Point2d place = layout[static_cast<size_t>(id)];
        dots.push_back({id, raw, tangents[static_cast<size_t>(id)], place.y, place.x == 0.0 && place.y == 0.0});
    }
    return dots;
}

Dots without(const Dots& dots, size_t skip) {
    Dots rest;
    rest.reserve(dots.size());
    for (size_t i = 0; i < dots.size(); ++i) {
        if (i != skip) rest.push_back(dots[i]);
    }
    return rest;
}

struct Sides {
    int above = 0;
    int below = 0;
};
Sides count_sides(const Dots& dots) {
    Sides sides;
    for (const Dot& dot : dots) {
        sides.above += dot.height > 0.0;
        sides.below += dot.height < 0.0;
    }
    return sides;
}

int count_centres(const Dots& dots) {
    return static_cast<int>(std::count_if(dots.begin(), dots.end(), [](const Dot& dot) { return dot.centre; }));
}

double length(cv::Point2d p) { return std::hypot(p.x, p.y); }

std::vector<double> lengths(const std::vector<cv::Point2d>& points) {
    std::vector<double> out;
    out.reserve(points.size());
    std::transform(points.begin(), points.end(), std::back_inserter(out), length);
    return out;
}

double mean(const std::vector<double>& values) {
    double sum = 0.0;
    for (const double v : values) sum += v;
    return sum / static_cast<double>(values.size());
}

double median_or_nan(std::vector<double> values) {
    if (std::any_of(values.begin(), values.end(), [](double v) { return std::isnan(v); })) return kNan;
    return refinement::median(std::move(values));
}

std::vector<double> finite_only(std::vector<double> values) {
    values.erase(std::remove_if(values.begin(), values.end(), [](double v) { return !std::isfinite(v); }), values.end());
    return values;
}

cv::Point2d error_deg(cv::Point2d read, cv::Point2d truth) {
    return {(std::atan(read.x) - std::atan(truth.x)) * kDegrees, (std::atan(read.y) - std::atan(truth.y)) * kDegrees};
}
cv::Point2d fit_error(const Transform& fit, const Dot& dot) { return error_deg(apply(fit, dot.raw), dot.tangent); }

std::vector<cv::Point2d> fit_errors(const Transform& fit, const Dots& dots) {
    std::vector<cv::Point2d> errors;
    errors.reserve(dots.size());
    for (const Dot& dot : dots) errors.push_back(fit_error(fit, dot));
    return errors;
}

// As Python prints a list of values rounded to 4 places
std::string list_text(const std::vector<double>& values) {
    std::string out = "[";
    for (const double v : values) {
        std::string text = fmt::format("{:.4f}", v);
        if (text.find('.') != std::string::npos) {
            while (text.back() == '0' && text[text.size() - 2] != '.') text.pop_back();
        }
        if (out.size() > 1) out += ", ";
        out += text;
    }
    return out + "]";
}

std::string dropped_text(const std::vector<std::pair<int, double>>& dropped, const char* suffix) {
    std::vector<std::string> parts;
    for (const auto& [dot, error] : dropped) parts.push_back(fmt::format("{} ({:.1f} deg{})", dot, error, suffix));
    return fmt::format("{}", fmt::join(parts, ", "));
}

// ---- Least squares ----

constexpr size_t kMaxColumns = 4;

// The smallest x with the least |a x - t|, as numpy's lstsq: directions the columns do not cover are left out.
// a: column by column
std::array<double, kMaxColumns> least_squares(std::vector<double> a, const std::vector<double>& t, size_t columns) {
    const size_t rows = t.size();
    constexpr double kEps = std::numeric_limits<double>::epsilon();
    const auto dot = [&](const double* p, const double* q) {
        double sum = 0.0;
        for (size_t i = 0; i < rows; ++i) sum += p[i] * q[i];
        return sum;
    };
    // One-sided Jacobi: turns pairs of columns until all stand at right angles. a is then U * S
    std::array<std::array<double, kMaxColumns>, kMaxColumns> v{};
    for (size_t i = 0; i < columns; ++i) v[i][i] = 1.0;
    for (int sweep = 0; sweep < 40; ++sweep) {
        bool turned = false;
        for (size_t i = 0; i + 1 < columns; ++i) {
            for (size_t j = i + 1; j < columns; ++j) {
                double* p = a.data() + i * rows;
                double* q = a.data() + j * rows;
                const double pp = dot(p, p), qq = dot(q, q), pq = dot(p, q);
                if (!(std::abs(pq) > kEps * std::sqrt(pp * qq))) continue;
                turned = true;
                const double zeta = (qq - pp) / (2.0 * pq);
                const double tangent = std::copysign(1.0 / (std::abs(zeta) + std::hypot(1.0, zeta)), zeta);
                const double c = 1.0 / std::hypot(1.0, tangent), s = c * tangent;
                const auto turn = [c, s](double& x, double& y) {
                    const double old = x;
                    x = c * old - s * y;
                    y = s * old + c * y;
                };
                for (size_t r = 0; r < rows; ++r) turn(p[r], q[r]);
                for (size_t r = 0; r < columns; ++r) turn(v[r][i], v[r][j]);
            }
        }
        if (!turned) break;
    }
    std::array<double, kMaxColumns> sizes{};
    for (size_t i = 0; i < columns; ++i) sizes[i] = std::sqrt(dot(a.data() + i * rows, a.data() + i * rows));
    const double least = kEps * static_cast<double>(std::max(rows, columns)) * *std::max_element(sizes.begin(), sizes.end());
    std::array<double, kMaxColumns> x{};
    for (size_t i = 0; i < columns; ++i) {
        if (sizes[i] <= least) continue;
        const double part = dot(a.data() + i * rows, t.data()) / sizes[i] / sizes[i];
        for (size_t r = 0; r < columns; ++r) x[r] += v[r][i] * part;
    }
    return x;
}

// ---- The full fit ----

// The fit of all dots but left_out. When that is the only centre dot, it still tells where straight ahead is read
Transform solve_angle_fit(const Dots& dots, Saturation saturation, const Dot* left_out = nullptr) {
    const auto used = [left_out](const Dot& dot) { return !left_out || dot.id != left_out->id; };
    const auto rows = static_cast<size_t>(std::count_if(dots.begin(), dots.end(), used));
    std::vector<double> x(rows), y(rows), root(rows), tx(rows), ty(rows);
    int centres = 0, above = 0, below = 0;
    double centre_y = 0.0;
    size_t row = 0;
    for (const Dot& dot : dots) {
        if (!used(dot)) continue;
        x[row] = desaturate(dot.raw.x, saturation.first);
        y[row] = desaturate(dot.raw.y, saturation.second);
        above += dot.height > 0.0;
        below += dot.height < 0.0;
        if (dot.centre) {
            ++centres;
            centre_y += y[row];
        }
        ++row;
    }
    // One gain above and one below straight ahead, where there are dots to tell them
    const bool hinge = (centres > 0 || (left_out && left_out->centre)) && above >= kMinSideDots && below >= kMinSideDots;
    const double y0 = !hinge ? 0.0 : centres > 0 ? centre_y / centres : desaturate(left_out->raw.y, saturation.second);
    const double centre_weight = kCentreWeight / std::max(1, centres);
    row = 0;
    for (const Dot& dot : dots) {
        if (!used(dot)) continue;
        root[row] = std::sqrt(dot.centre ? centre_weight : 1.0);
        tx[row] = dot.tangent.x * root[row];
        ty[row] = dot.tangent.y * root[row];
        ++row;
    }
    std::vector<double> a(rows * (hinge ? 4 : 3));
    for (size_t r = 0; r < rows; ++r) {
        a[r] = x[r] * root[r];
        a[rows + r] = y[r] * root[r];
        a[2 * rows + r] = root[r];
        if (hinge) a[3 * rows + r] = std::max(y[r] - y0, 0.0) * root[r];
    }
    const auto sx = least_squares({a.begin(), a.begin() + static_cast<std::ptrdiff_t>(3 * rows)}, tx, 3);
    const auto sy = least_squares(std::move(a), ty, hinge ? 4 : 3);
    Transform fit{{sx[0], sx[1], sy[0], sy[1], y0, sy[1] + sy[3]}, {sx[2], sy[2]}, std::string(kSpaceAngle)};
    if (saturation.first > 0.0 || saturation.second > 0.0) {
        fit.w.push_back(saturation.first);
        fit.w.push_back(saturation.second);
    }
    return fit;
}

Saturation choose_saturation(const Dots& dots, bool quiet);

std::vector<cv::Point2d> heldout_errors(const Dots& dots, std::optional<Saturation> saturation) {
    std::vector<cv::Point2d> errors;
    errors.reserve(dots.size());
    for (size_t i = 0; i < dots.size(); ++i) {
        const Saturation chosen = saturation ? *saturation : choose_saturation(without(dots, i), true);
        errors.push_back(fit_error(clamp_angle_transform(solve_angle_fit(dots, chosen, &dots[i])).transform, dots[i]));
    }
    return errors;
}

Saturation choose_saturation(const Dots& dots, bool quiet) {
    constexpr Saturation kStraight{0.0, 0.0};
    Saturation best = kStraight;
    double best_score = kInf;
    std::optional<double> straight;
    for (const double x : kSaturations) {
        for (const double y : kSaturations) {
            const Saturation saturation{x, y};
            if (!new_fit_is_sane(clamp_angle_transform(solve_angle_fit(dots, saturation)).transform)) continue;
            auto errors = finite_only(lengths(heldout_errors(dots, saturation)));
            if (errors.empty()) continue;
            const double score = refinement::median(std::move(errors));
            if (saturation == kStraight) straight = score;
            if (score < best_score) {
                best = saturation;
                best_score = score;
            }
        }
    }
    if (best_score == kInf) return kStraight;
    if (straight && best_score > kCurveMargin * *straight) {
        best = kStraight;
        best_score = *straight;
    }
    if (!quiet) {
        logger.info(
            "NEXT smart cal: held-out median error {:.1f} deg with saturation {:g} sideways, {:g} vertical (straight fit {})", best_score,
            best.first, best.second, straight ? fmt::format("{:.1f} deg", *straight) : "rejected");
    }
    return best;
}

// The dot that fits worst with the others, if it fits badly enough to be dropped. The only centre dot always stays
struct Outlier {
    size_t index = 0;
    double error = 0.0;
    double limit = 0.0;
};
std::optional<Outlier> find_outlier(const Dots& dots, const std::vector<double>& errors) {
    const bool spare_centre = count_centres(dots) > 1;
    std::optional<size_t> worst;
    for (size_t i = 0; i < dots.size(); ++i) {
        if ((spare_centre || !dots[i].centre) && std::isfinite(errors[i]) && (!worst || errors[i] > errors[*worst])) worst = i;
    }
    if (!worst) return std::nullopt;
    std::vector<double> rest = errors;
    rest.erase(rest.begin() + static_cast<std::ptrdiff_t>(*worst));
    rest = finite_only(std::move(rest));
    if (rest.empty()) return std::nullopt;
    const double limit = std::max(kOutlierMinDeg, kOutlierRatio * refinement::median(std::move(rest)));
    if (errors[*worst] <= limit) return std::nullopt;
    return Outlier{*worst, errors[*worst], limit};
}

struct Kept {
    Dots dots;
    std::vector<std::pair<int, double>> dropped;
};
Kept drop_inconsistent(const Dots& dots, Saturation saturation) {
    Kept out{dots, {}};
    Dots removed;  // as out.dropped
    for (size_t round = 0; round < 2 * kMaxDropped + 2; ++round) {
        if (out.dots.size() <= static_cast<size_t>(kMinDots) || out.dropped.size() >= kMaxDropped) break;
        const auto outlier = find_outlier(out.dots, lengths(heldout_errors(out.dots, saturation)));
        if (!outlier) break;
        // One bad dot can make a good one look worse: those dropped before get another chance without this one
        const Dots earlier = removed;
        const auto at = out.dots.begin() + static_cast<std::ptrdiff_t>(outlier->index);
        out.dropped.emplace_back(at->id, outlier->error);
        removed.push_back(*at);
        out.dots.erase(at);
        for (const Dot& dot : earlier) {
            const Transform fit = clamp_angle_transform(solve_angle_fit(out.dots, saturation, &dot)).transform;
            if (!(length(fit_error(fit, dot)) <= outlier->limit)) continue;
            const auto by_id = [](const Dot& a, const Dot& b) { return a.id < b.id; };
            out.dots.insert(std::upper_bound(out.dots.begin(), out.dots.end(), dot, by_id), dot);
            const auto same = [&dot](const auto& other) { return other.first == dot.id; };
            const auto found = std::find_if(out.dropped.begin(), out.dropped.end(), same);
            removed.erase(removed.begin() + (found - out.dropped.begin()));
            out.dropped.erase(found);
        }
    }
    return out;
}

bool has_dot(const Dots& dots, int id) {
    return std::any_of(dots.begin(), dots.end(), [id](const Dot& dot) { return dot.id == id; });
}

std::vector<int> unrested_among(const EyeCapture& capture, const Dots& dots) {
    std::vector<int> out;
    std::copy_if(capture.unrested.begin(), capture.unrested.end(), std::back_inserter(out), [&](int id) { return has_dot(dots, id); });
    return out;
}

struct Solution {
    Transform fit;
    Dots dots;  // the ones it was made from
};

std::optional<Solution> full_fit(const EyeCapture& capture, Dots dots, size_t dots_total, EyeResult& result) {
    const int eye = static_cast<int>(capture.eye);
    if (dots.size() < static_cast<size_t>(kMinDots)) {
        result.reason = "too_few_dots";
        logger.warning("NEXT smart cal (eye {}): only {}/{} dots captured (<{}); skipping the full fit.", eye, dots.size(), dots_total,
                       kMinDots);
        return std::nullopt;
    }
    cv::Point2d low = dots[0].raw, high = low;
    for (const Dot& dot : dots) {
        low = {std::min(low.x, dot.raw.x), std::min(low.y, dot.raw.y)};
        high = {std::max(high.x, dot.raw.x), std::max(high.y, dot.raw.y)};
    }
    const cv::Point2d spread = high - low;
    if (std::min(spread.x, spread.y) < kMinRawSpread) {
        logger.warning(
            "NEXT smart cal (eye {}): raw gaze spread {:.3f}/{:.3f} (x/y) is too small for the full fit - was the eye following the dots?",
            eye, spread.x, spread.y);
        result.reason = "no_spread";
        return std::nullopt;
    }

    Saturation saturation = choose_saturation(dots, false);
    Kept kept = drop_inconsistent(dots, saturation);
    if (!kept.dropped.empty()) {
        saturation = choose_saturation(kept.dots, false);
        kept = drop_inconsistent(dots, saturation);
    }
    dots = std::move(kept.dots);
    result.dropped = std::move(kept.dropped);
    result.dots_used = static_cast<int>(dots.size());
    result.unrested = unrested_among(capture, dots);
    if (!result.unrested.empty()) {
        logger.warning(
            "NEXT smart cal (eye {}): the gaze did not rest on {} of the {} dots used ({}); they are taken from its steadiest moment on "
            "each. A noisy camera image does this.",
            eye, result.unrested.size(), dots.size(), fmt::join(result.unrested, ", "));
    }
    if (!result.dropped.empty()) {
        logger.warning("NEXT smart cal (eye {}): dropped {} dot(s) that do not fit with the others: {}", eye, result.dropped.size(),
                       dropped_text(result.dropped, " held out"));
    }
    const Sides sides = count_sides(dots);
    if (std::min(sides.above, sides.below) < kMinSideDots) {
        logger.warning("NEXT smart cal (eye {}): {} dot(s) above and {} below the centre: the full fit needs {} on each side.", eye,
                       sides.above, sides.below, kMinSideDots);
        result.reason = "one_sided";
        return std::nullopt;
    }

    const Transform solved = solve_angle_fit(dots, saturation);
    const auto errors = fit_errors(solved, dots);
    const auto heldout = heldout_errors(dots, std::nullopt);
    const auto scores = finite_only(lengths(heldout));
    if (!scores.empty()) {
        result.heldout_mean = mean(scores);
        result.heldout_worst = *std::max_element(scores.begin(), scores.end());
    }
    std::string table;
    for (size_t i = 0; i < dots.size(); ++i) {
        const Dot& dot = dots[i];
        table += fmt::format(
            "\n  {:2d} ({:+.3f}, {:+.3f}) -> ({:+5.1f}, {:+5.1f})  err ({:+.1f}, {:+.1f})  held-out ({:+.1f}, {:+.1f})", dot.id, dot.raw.x,
            dot.raw.y, std::atan(dot.tangent.x) * kDegrees, std::atan(dot.tangent.y) * kDegrees, errors[i].x, errors[i].y, heldout[i].x,
            heldout[i].y);
    }
    logger.info("NEXT smart cal (eye {}) captures: dot raw -> dot angle (yaw, pitch deg), fit error and held-out error (deg):{}", eye,
                table);

    const double residual = mean(lengths(errors));
    result.fit_error = residual;
    if (residual > kMaxResidualDeg) {
        logger.warning(
            "NEXT smart cal (eye {}): the full fit misses its own dots by {:.1f} deg on average (limit {:.0f}; attempted W={} B={}): "
            "captures look inconsistent.",
            eye, residual, kMaxResidualDeg, list_text(solved.w), list_text(solved.b));
        result.reason = "inconsistent";
        return std::nullopt;
    }
    const Clamped clamped = clamp_angle_transform(solved);
    if (clamped.clamped) {
        logger.info("NEXT smart cal (eye {}): fit W={} B={} exceeds gain {:.1f}; clamped to W={} B={} (model under-reads this user).", eye,
                    list_text(solved.w), list_text(solved.b), kMaxGain, list_text(clamped.transform.w), list_text(clamped.transform.b));
    }
    if (!new_fit_is_sane(clamped.transform)) {
        logger.warning("NEXT smart cal (eye {}): rejected degenerate transform W={} B={} (gain or centre out of bounds).", eye,
                       list_text(clamped.transform.w), list_text(clamped.transform.b));
        result.reason = "degenerate";
        return std::nullopt;
    }
    if (!result.heldout_mean) {
        logger.warning("NEXT smart cal (eye {}): the full fit could not be scored.", eye);
        result.reason = "degenerate";
        return std::nullopt;
    }
    return Solution{clamped.transform, std::move(dots)};
}

// ---- The basic fit: a scale and an offset per axis on the model's own angles. Dot::raw is in tangents here ----

struct BasicMode {
    enum class Vertical { Fixed, Together, Split };
    bool scale_x = false;
    Vertical vertical = Vertical::Fixed;
};

struct Limits {
    double yaw, up, down;  // tangents the model calls 1
};
Limits model_limits(const Settings& settings) {
    const GazeRangeDeg range = model_gaze_range_deg(settings);
    return {std::tan(range.yaw / kDegrees), std::tan(range.up / kDegrees), std::tan(range.down / kDegrees)};
}

struct BasicFit {
    double scale_x = 1.0, offset_x = 0.0;
    double up = 1.0, down = 1.0, offset_y = 0.0;
    bool has_up = false, has_down = false;  // whether enough dots tell that side's scale

    double scale_up() const { return has_up ? up : 1.0; }
    double scale_down() const { return has_down ? down : 1.0; }
    cv::Point2d error_deg(const Dot& dot) const {
        const cv::Point2d read{scale_x * dot.raw.x + offset_x, (dot.raw.y >= 0.0 ? scale_up() : scale_down()) * dot.raw.y + offset_y};
        return smartcal::error_deg(read, dot.tangent);
    }
    Transform transform(const Limits& limits) const {
        return {{scale_x * limits.yaw, 0.0, 0.0, scale_down() * limits.down, 0.0, scale_up() * limits.up},
                {offset_x, offset_y},
                std::string(kSpaceAngle)};
    }
};

std::vector<double> basic_weights(const Dots& dots) {
    const int centres = count_centres(dots);
    const double centre = std::max(kCentreWeight, static_cast<double>(dots.size()) - centres) / std::max(1, centres);
    std::vector<double> weights;
    weights.reserve(dots.size());
    for (const Dot& dot : dots) weights.push_back(dot.centre ? centre : 1.0);
    return weights;
}

double average(const std::vector<double>& values, const std::vector<double>& weights) {
    double sum = 0.0, total = 0.0;
    for (size_t i = 0; i < values.size(); ++i) {
        sum += values[i] * weights[i];
        total += weights[i];
    }
    return sum / total;
}

double limit(double v, double bound) { return std::clamp(v, -bound, bound); }

struct AxisFit {
    double scale = 1.0;
    double offset = 0.0;
};
// scaled: the dots the scale applies to and is told by; the rest are read as they are
AxisFit basic_axis(const std::vector<double>& u, std::vector<double> t, std::vector<double> weights, const Dots& dots,
                   const std::vector<bool>& scaled, bool scale, double max_scale, double max_bias) {
    const size_t n = u.size();
    double s = 1.0;
    if (scale && std::count(scaled.begin(), scaled.end(), true) >= 2) {
        std::vector<double> f(n);
        for (size_t i = 0; i < n; ++i) {
            f[i] = scaled[i] ? u[i] : 0.0;
            t[i] -= scaled[i] ? 0.0 : u[i];
        }
        const double mf = average(f, weights), mt = average(t, weights);
        double var = 0.0, cov = 0.0;
        for (size_t i = 0; i < n; ++i) {
            var += weights[i] * (f[i] - mf) * (f[i] - mf);
            cov += weights[i] * (f[i] - mf) * (t[i] - mt);
        }
        if (var > 1e-12) s = cov / var;
        s = std::min(max_scale, std::max(kBasicMinScale, s));
        for (size_t i = 0; i < n; ++i) t[i] -= s * f[i];
    } else {
        const bool any_centre = count_centres(dots) > 0;
        for (size_t i = 0; i < n; ++i) {
            if (any_centre && !dots[i].centre) weights[i] = 0.0;
            t[i] -= u[i];
        }
    }
    return {s, limit(average(t, weights), max_bias)};
}

struct SplitFit {
    double up, down, offset;
};
// Up and down each get a scale, on one shared offset
SplitFit basic_split_axis(const std::vector<double>& u, std::vector<double> t, const std::vector<double>& weights, double max_scale,
                          double max_bias) {
    const size_t n = u.size();
    std::vector<double> a(3 * n), scaled_t(n);
    for (size_t i = 0; i < n; ++i) {
        const double root = std::sqrt(weights[i]);
        a[i] = std::max(u[i], 0.0) * root;
        a[n + i] = std::min(u[i], 0.0) * root;
        a[2 * n + i] = root;
        scaled_t[i] = t[i] * root;
    }
    const auto solved = least_squares(std::move(a), scaled_t, 3);
    double up = std::min(max_scale, std::max(kBasicMinScale, solved[0]));
    double down = std::min(max_scale, std::max(kBasicMinScale, solved[1]));
    const double most = kBasicMaxSideRatio * std::min(up, down);
    up = std::min(up, most);
    down = std::min(down, most);
    for (size_t i = 0; i < n; ++i) t[i] -= std::max(u[i], 0.0) * up + std::min(u[i], 0.0) * down;
    return {up, down, limit(average(t, weights), max_bias)};
}

BasicFit basic_solve(const Dots& dots, BasicMode mode, const Limits& limits) {
    const size_t n = dots.size();
    const std::vector<double> weights = basic_weights(dots);
    const Sides sides = count_sides(dots);
    BasicFit fit;
    fit.has_up = sides.above >= kMinSideDots;
    fit.has_down = sides.below >= kMinSideDots;
    std::vector<double> ux(n), uy(n), tx(n), ty(n);
    std::vector<bool> everywhere(n, true), on_side(n);
    for (size_t i = 0; i < n; ++i) {
        ux[i] = dots[i].raw.x;
        uy[i] = dots[i].raw.y;
        tx[i] = dots[i].tangent.x;
        ty[i] = dots[i].tangent.y;
        on_side[i] = uy[i] >= 0.0 ? fit.has_up : fit.has_down;
    }
    const double max_gain = kMaxGain * kAngleRef;
    double max_sx = max_gain / limits.yaw, max_sy = max_gain / std::max(limits.up, limits.down);
    double max_bias = kBasicMaxBias * kAngleRef;
    for (int step = 0; step < kBasicBackoffSteps; ++step) {
        const AxisFit x = basic_axis(ux, tx, weights, dots, everywhere, mode.scale_x, max_sx, max_bias);
        fit.scale_x = x.scale;
        fit.offset_x = x.offset;
        if (mode.vertical == BasicMode::Vertical::Split && fit.has_up && fit.has_down) {
            const SplitFit y = basic_split_axis(uy, ty, weights, max_sy, max_bias);
            fit.up = y.up;
            fit.down = y.down;
            fit.offset_y = y.offset;
        } else {
            const AxisFit y = basic_axis(uy, ty, weights, dots, on_side, mode.vertical != BasicMode::Vertical::Fixed, max_sy, max_bias);
            fit.up = fit.down = y.scale;
            fit.offset_y = y.offset;
        }
        if (transform_is_sane(fit.transform(limits))) break;
        const double vertical = std::max(fit.up, fit.down);
        if (std::max(fit.scale_x, vertical) > 1.0) {
            max_sx = std::min(max_sx, 0.9 * fit.scale_x);
            max_sy = std::min(max_sy, 0.9 * vertical);
        } else {
            max_bias *= 0.8;
        }
    }
    return fit;
}

BasicMode basic_choose(const Dots& dots, const Limits& limits);

// Held-out errors; without a mode each fit also chooses its own
std::vector<cv::Point2d> basic_heldout(const Dots& dots, const Limits& limits, std::optional<BasicMode> mode) {
    std::vector<cv::Point2d> errors(dots.size(), {kNan, kNan});
    if (dots.size() < 3) return errors;
    for (size_t i = 0; i < dots.size(); ++i) {
        const Dots others = without(dots, i);
        errors[i] = basic_solve(others, mode ? *mode : basic_choose(others, limits), limits).error_deg(dots[i]);
    }
    return errors;
}

BasicMode basic_choose(const Dots& dots, const Limits& limits) {
    using Vertical = BasicMode::Vertical;
    struct Errors {
        std::vector<double> x, y;
    };
    const auto errors = [&](BasicMode mode) {
        Errors out;
        for (const cv::Point2d& e : basic_heldout(dots, limits, mode)) {
            out.x.push_back(std::abs(e.x));
            out.y.push_back(std::abs(e.y));
        }
        return Errors{finite_only(std::move(out.x)), finite_only(std::move(out.y))};
    };
    const auto middle = [](const std::vector<double>& e) { return e.empty() ? kInf : refinement::median(e); };
    const auto average = [](const std::vector<double>& e) { return e.empty() ? kInf : mean(e); };

    const Errors fixed = errors({false, Vertical::Fixed}), scaled = errors({true, Vertical::Together});
    BasicMode mode;
    mode.scale_x = middle(scaled.x) < kBasicScaleMargin * middle(fixed.x);
    const bool scale_y = middle(scaled.y) < kBasicScaleMargin * middle(fixed.y);
    mode.vertical = scale_y ? Vertical::Together : Vertical::Fixed;
    const Sides sides = count_sides(dots);
    if (sides.above >= kMinSideDots && sides.below >= kMinSideDots) {
        // By the mean: a side that reads short is a minority of the dots, which a median does not see
        const double single = average(scale_y ? scaled.y : fixed.y);
        if (average(errors({mode.scale_x, Vertical::Split}).y) < kBasicScaleMargin * single) mode.vertical = Vertical::Split;
    }
    return mode;
}

Kept basic_drop_outliers(Dots dots, const Limits& limits) {
    Kept out{std::move(dots), {}};
    const size_t max_dropped = std::max(kMaxDropped, out.dots.size() / 3);
    while (out.dots.size() > kBasicMinDots && out.dropped.size() < max_dropped) {
        const auto outlier = find_outlier(out.dots, lengths(basic_heldout(out.dots, limits, basic_choose(out.dots, limits))));
        if (!outlier) break;
        const auto at = out.dots.begin() + static_cast<std::ptrdiff_t>(outlier->index);
        out.dropped.emplace_back(at->id, outlier->error);
        out.dots.erase(at);
    }
    return out;
}

// The held-out error of guessing the middle of the other dots, without looking at the gaze
double null_heldout_deg(const Dots& dots) {
    std::vector<double> errors;
    for (size_t i = 0; i < dots.size(); ++i) {
        const Dots others = without(dots, i);
        const std::vector<double> weights = basic_weights(others);
        std::vector<double> x, y;
        for (const Dot& dot : others) {
            x.push_back(dot.tangent.x);
            y.push_back(dot.tangent.y);
        }
        errors.push_back(length(error_deg({average(x, weights), average(y, weights)}, dots[i].tangent)));
    }
    return mean(errors);
}

std::optional<Solution> basic_fit(const EyeCapture& capture, const Dots& captured, const Settings& settings, EyeResult& result) {
    using Vertical = BasicMode::Vertical;
    const int eye = static_cast<int>(capture.eye);
    result.dots_used = static_cast<int>(captured.size());
    if (captured.size() < kBasicMinDots) {
        result.reason = "too_few_dots";
        return std::nullopt;
    }
    const Limits limits = model_limits(settings);
    Dots dots = captured;
    for (Dot& dot : dots) dot.raw = model_gaze_to_tangents(dot.raw, settings);
    Kept kept = basic_drop_outliers(std::move(dots), limits);
    dots = std::move(kept.dots);
    result.dropped = std::move(kept.dropped);
    result.dots_used = static_cast<int>(dots.size());
    const BasicMode mode = basic_choose(dots, limits);
    const BasicFit fit = basic_solve(dots, mode, limits);
    const auto heldout = finite_only(lengths(basic_heldout(dots, limits, std::nullopt)));
    if (heldout.empty()) {
        result.reason = "degenerate";
        return std::nullopt;
    }
    result.heldout_mean = mean(heldout);
    result.heldout_worst = *std::max_element(heldout.begin(), heldout.end());
    std::vector<double> errors;
    for (const Dot& dot : dots) errors.push_back(length(fit.error_deg(dot)));
    result.fit_error = mean(errors);
    const double null = null_heldout_deg(dots);
    logger.info(
        "NEXT smart cal (eye {}): basic fit from {} dots (scale {:.2f} sideways{}, {:.2f} up / {:.2f} down{}, offset {:+.1f}/{:+.1f} "
        "deg): held-out {:.1f} deg (worst {:.1f}), no gaze {:.1f} deg{}",
        eye, dots.size(), fit.scale_x, mode.scale_x ? "" : " fixed", fit.scale_up(), fit.scale_down(),
        mode.vertical == Vertical::Fixed ? " fixed" : (mode.vertical == Vertical::Together ? " together" : ""),
        std::atan(fit.offset_x) * kDegrees, std::atan(fit.offset_y) * kDegrees, *result.heldout_mean, *result.heldout_worst, null,
        result.dropped.empty() ? "" : "; dropped " + dropped_text(result.dropped, ""));
    if (*result.heldout_mean > std::min(kBasicMaxHeldoutDeg, kBasicSignalRatio * null)) {
        logger.warning(
            "NEXT smart cal (eye {}): the basic fit misses by {:.1f} deg held out, against {:.1f} deg for no gaze at all: the captures "
            "carry too little gaze to calibrate on.",
            eye, *result.heldout_mean, null);
        result.reason = "inconsistent";
        return std::nullopt;
    }
    Solution solution{fit.transform(limits), {}};
    if (!new_fit_is_sane(solution.fit)) {
        logger.warning("NEXT smart cal (eye {}): rejected basic transform W={} B={}.", eye, list_text(solution.fit.w),
                       list_text(solution.fit.b));
        result.reason = "degenerate";
        return std::nullopt;
    }
    std::copy_if(captured.begin(), captured.end(), std::back_inserter(solution.dots), [&](const Dot& dot) { return has_dot(dots, dot.id); });
    return solution;
}

void score_fit(const Solution& solution, const std::optional<Transform>& current, const Settings& settings, Outcome outcome,
               bool for_both_eyes, EyeResult& result) {
    const int eye = static_cast<int>(result.eye);
    const char* kind = outcome == Outcome::AppliedBasic ? "basic fit" : "new fit";
    std::vector<double> before;
    for (const Dot& dot : solution.dots) before.push_back(length(error_deg(current_gaze_tangents(current, dot.raw, settings), dot.tangent)));
    const double current_mean = mean(before);
    if (std::isfinite(current_mean)) result.current_mean = current_mean;
    logger.info("NEXT smart cal (eye {}): {} {:.1f} deg held out; the mapping it replaces read these dots {:.1f} deg off.", eye, kind,
                *result.heldout_mean, current_mean);
    result.outcome = outcome;
    const auto errors = lengths(fit_errors(solution.fit, solution.dots));
    const auto& w = solution.fit.w;
    logger.info(
        "NEXT smart cal (eye {}{}): {} from {} dots: W={} B={}, mean error {:.1f} deg (worst {:.1f}), held-out {:.1f} deg (worst {:.1f}), "
        "vertical gain up/down {:.2f}",
        eye, for_both_eyes ? ", dominant: applied to both eyes" : "", kind, solution.dots.size(), list_text(w), list_text(solution.fit.b),
        mean(errors), *std::max_element(errors.begin(), errors.end()), *result.heldout_mean, *result.heldout_worst,
        w[3] != 0.0 ? w[5] / w[3] : kNan);
}

const char* outcome_name(Outcome outcome) {
    switch (outcome) {
        case Outcome::Applied: return "applied";
        case Outcome::AppliedBasic: return "applied_basic";
        case Outcome::Rejected: break;
    }
    return "rejected";
}

}  // namespace

Json to_json(const EyeResult& result) {
    const auto optional = [](const auto& value) { return value ? Json(*value) : Json(); };
    return {
        {"eye", result.eye == EyeId::Left ? "left" : "right"},
        {"dots_total", result.dots_total},
        {"outcome", outcome_name(result.outcome)},
        {"reason", optional(result.reason)},
        {"dots_used", result.dots_used},
        {"dropped", result.dropped},
        {"unrested", result.unrested},
        {"fit_error", optional(result.fit_error)},
        {"heldout_mean", optional(result.heldout_mean)},
        {"heldout_worst", optional(result.heldout_worst)},
        {"current_mean", optional(result.current_mean)},
        {"full_fit", optional(result.full_fit)},
    };
}

bool gaze_fit_applied(std::span<const EyeResult> results) {
    return std::any_of(results.begin(), results.end(), [](const EyeResult& result) { return result.outcome != Outcome::Rejected; });
}

EyeFit fit_eye(const EyeCapture& capture, const std::optional<Transform>& current, std::span<const cv::Point2d> tangents, Layout layout,
               const Settings& settings, bool for_both_eyes) {
    const Dots captured = collect(dot_medians(capture, static_cast<int>(layout.size())), tangents, layout);
    EyeResult full;
    full.eye = capture.eye;
    full.dots_total = static_cast<int>(layout.size());
    full.dots_used = static_cast<int>(captured.size());
    if (auto solution = full_fit(capture, captured, layout.size(), full)) {
        score_fit(*solution, current, settings, Outcome::Applied, for_both_eyes, full);
        return {std::move(solution->fit), std::move(full)};
    }
    EyeResult basic;
    basic.eye = capture.eye;
    basic.dots_total = full.dots_total;
    basic.full_fit = full.reason;
    if (auto solution = basic_fit(capture, captured, settings, basic)) {
        score_fit(*solution, current, settings, Outcome::AppliedBasic, for_both_eyes, basic);
        basic.unrested = unrested_among(capture, solution->dots);
        return {std::move(solution->fit), std::move(basic)};
    }
    return {std::nullopt, std::move(full)};
}

void log_shared_fit(const EyeCapture& other, EyeId fitted_eye, const Transform& fit, std::span<const cv::Point2d> tangents,
                    Layout layout) {
    const Medians medians = dot_medians(other, static_cast<int>(layout.size()));
    if (medians.size() < static_cast<size_t>(kMinDots)) return;
    const auto errors = fit_errors_deg(fit, medians, tangents);
    cv::Point2d offset;
    for (const cv::Point2d& e : errors) offset += e;
    offset /= static_cast<double>(errors.size());
    logger.info("NEXT smart cal (eye {} under the fit of eye {}): mean error {:.1f} deg, mean offset (yaw {:+.1f}, pitch {:+.1f})",
                static_cast<int>(other.eye), static_cast<int>(fitted_eye), mean(lengths(errors)), offset.x, offset.y);
}

Neutrals fit_neutrals(const EyeCapture& capture) {
    const int eye = static_cast<int>(capture.eye);
    std::vector<double> lids, brows;
    for (const auto& [dot, samples] : capture.samples) {
        for (const Sample& sample : samples) {
            lids.push_back(sample.lid);
            brows.push_back(sample.brow);
        }
    }
    const size_t count = lids.size();
    if (count < kMinNeutralSamples) {
        logger.warning("NEXT smart cal (eye {}): only {} lid/brow samples (<{}); keeping previous lid/brow calibration.", eye, count,
                       kMinNeutralSamples);
        return {};
    }
    const double lid = median_or_nan(std::move(lids)), brow = median_or_nan(std::move(brows));
    logger.info("NEXT smart cal (eye {}): neutral lid {:.3f} -> {:.2f}, brow {:.3f} -> {:.2f} ({} samples)", eye, lid, kLidTarget, brow,
                kBrowTarget, count);
    Neutrals out;
    if (lid >= kLidNeutralMin && lid <= kLidNeutralMax) {
        out.lid = lid;
    } else {
        logger.warning(
            "NEXT smart cal (eye {}): neutral eyelid {:.3f} is outside [{:.2f}, {:.2f}] - were the eyes open and relaxed? Keeping the "
            "previous lid calibration.",
            eye, lid, kLidNeutralMin, kLidNeutralMax);
    }
    if (brow >= kBrowNeutralMin && brow <= kBrowNeutralMax) {
        out.brow = brow;
    } else {
        logger.warning("NEXT smart cal (eye {}): neutral eyebrow {:.3f} is outside [{:.2f}, {:.2f}]. Keeping the previous brow calibration.",
                       eye, brow, kBrowNeutralMin, kBrowNeutralMax);
    }
    return out;
}

std::optional<refinement::GazeRefinement> fit_session_gaze_refinement(const NextRefinement& model, std::span<const FittedEye> eyes,
                                                                      const Settings& settings,
                                                                      std::span<const refinement::PassRecord> passes,
                                                                      std::span<const refinement::CaptureEvent> events,
                                                                      const OverlayGazeRange& range, Layout layout) {
    using refinement::GazeSlot;
    const auto tangents = dot_tangents(range, layout);
    // In the per-eye modes only the dominant eye's gaze head is in use
    const bool fused = gaze_mode_from_settings(settings) == GazeMode::Fused;
    const EyeId dominant = dominant_eye_from_settings(settings);
    std::vector<const Transform*> fits;
    for (const FittedEye& eye : eyes) {
        if (eye.fit && (fused || eye.eye == dominant)) fits.push_back(&*eye.fit);
    }
    const GazeSlot head = fused ? GazeSlot::Fused : dominant == EyeId::Right ? GazeSlot::MonoR : GazeSlot::MonoL;
    const std::vector<GazeSlot> slots =
        fused ? std::vector<GazeSlot>(refinement::kGazeSlots.begin(), refinement::kGazeSlots.end()) : std::vector<GazeSlot>{head};
    const size_t column = 6 + 2 * static_cast<size_t>(head);
    const auto open_eyed = [&](const refinement::PassRecord& pass) {
        const bool left = head != GazeSlot::MonoR, right = head != GazeSlot::MonoL;
        return (!left || pass.lid(EyeId::Left) >= refinement::kGazeMinLid) && (!right || pass.lid(EyeId::Right) >= refinement::kGazeMinLid);
    };

    std::map<int, std::vector<refinement::PassRecord>> dot_frames;
    std::map<int, cv::Point2d> targets;
    for (const auto& [dot, spans] : refinement::capture_windows(events)) {
        if (dot < 0 || static_cast<size_t>(dot) >= tangents.size()) continue;
        auto& frames = dot_frames[dot];
        for (const auto& [start, end] : spans) {
            auto part = refinement::frames_between(passes, start, end);
            std::move(part.begin(), part.end(), std::back_inserter(frames));
        }
        std::vector<double> x, y;
        for (const refinement::PassRecord& pass : frames) {
            if (pass.vec.size() < column + 2 || !open_eyed(pass)) continue;
            x.push_back(pass.vec[column]);
            y.push_back(pass.vec[column + 1]);
        }
        if (x.empty()) continue;
        const cv::Point2d start{median_or_nan(std::move(x)), median_or_nan(std::move(y))};
        cv::Point2d sum;
        int found = 0;
        for (const Transform* fit : fits) {
            const auto to_tangents = [&](cv::Point2d raw) { return current_gaze_tangents(*fit, raw, settings); };
            if (const auto raw = refinement::invert_mapping(to_tangents, tangents[static_cast<size_t>(dot)], start)) {
                sum += *raw;
                ++found;
            }
        }
        if (found > 0) targets[dot] = sum / static_cast<double>(found);
    }

    refinement::GazeFit fit;
    if (model.feat_dim().value_or(0) != 0 && !targets.empty()) {
        const double started = now_s();
        fit = refinement::fit_gaze_refinement(dot_frames, targets, slots, model.model(), model.feat_dim(), model.tap_shape());
        logger.info("NEXT gaze refinement: fitted in {:.2f} s.", now_s() - started);
    }
    const auto score = [](const std::optional<double>& value) { return value ? fmt::format("{:.3f}", *value) : "-"; };
    for (const auto& [slot, report] : fit.reports) {
        logger.info("NEXT gaze refinement {}: {} (held-out dot error {:.3f} -> {} -> {}, {} frames on {} dots)",
                    refinement::slot_name(slot), report.kind, report.loto_none, score(report.loto_l1), score(report.cv_l3), report.frames,
                    report.targets);
    }
    if (!fit.refinement) {
        logger.info("NEXT gaze refinement: none kept for this session ({} of {} dots targeted).", targets.size(), tangents.size());
    }
    return std::move(fit.refinement);
}

// ---- The steps of the full fit ----

Medians dot_medians(const EyeCapture& capture, int dot_count) {
    Medians medians;
    for (const auto& [dot, samples] : capture.samples) {
        if (dot < 0 || dot >= dot_count) continue;
        std::vector<double> x, y;
        for (const Sample& sample : samples) {
            if (!(sample.lid >= capture.min_open_lid)) continue;
            x.push_back(sample.x);
            y.push_back(sample.y);
        }
        if (x.size() < kMinSamplesPerDot) continue;
        const cv::Point2d median{median_or_nan(std::move(x)), median_or_nan(std::move(y))};
        if (std::isfinite(median.x) && std::isfinite(median.y)) medians[dot] = median;
    }
    return medians;
}

Saturation choose_saturation(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout, bool quiet) {
    return choose_saturation(collect(medians, tangents, layout), quiet);
}

KeptDots drop_inconsistent_dots(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout, Saturation saturation) {
    Kept kept = drop_inconsistent(collect(medians, tangents, layout), saturation);
    KeptDots out;
    out.dropped = std::move(kept.dropped);
    for (const Dot& dot : kept.dots) out.kept[dot.id] = dot.raw;
    return out;
}

std::vector<cv::Point2d> fit_errors_deg(const Transform& fit, const Medians& medians, std::span<const cv::Point2d> tangents) {
    std::vector<cv::Point2d> errors;
    errors.reserve(medians.size());
    for (const auto& [dot, raw] : medians) errors.push_back(error_deg(apply(fit, raw), tangents[static_cast<size_t>(dot)]));
    return errors;
}

std::vector<cv::Point2d> heldout_errors_deg(const Medians& medians, std::span<const cv::Point2d> tangents, Layout layout,
                                            std::optional<Saturation> saturation) {
    return heldout_errors(collect(medians, tangents, layout), saturation);
}

}  // namespace etvr::smartcal
