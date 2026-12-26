#include "trackers/one_euro_filter.hpp"

#include <algorithm>
#include <cmath>
#include <locale>
#include <numbers>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace etvr {
namespace {

// Minimum dt the filter trusts: smaller deltas would blow up the derivative term
constexpr double kMinDtS = 1e-9;
// Fixed-step mode replays at most this many steps after a stall
constexpr int kMaxCatchupSteps = 32;

double smoothing_factor(double t_e, double cutoff) {
    const double r = 2 * std::numbers::pi * cutoff * t_e;
    return r / (r + 1);
}

double exponential_smoothing(double a, double x, double x_prev) { return a * x + (1 - a) * x_prev; }

}  // namespace

OneEuroFilter::OneEuroFilter(std::vector<double> x0, const OneEuroOptions& options, double t)
    : min_cutoff_(x0.size(), options.min_cutoff),
      beta_(x0.size(), options.beta),
      d_cutoff_(options.d_cutoff),
      x_prev_(std::move(x0)),
      dx_prev_(x_prev_.size(), 0.0),
      scratch_(x_prev_.size()),
      t_prev_(t),
      step_s_(options.step_s) {}

void OneEuroFilter::set_params(double min_cutoff, double beta) {
    std::fill(min_cutoff_.begin(), min_cutoff_.end(), min_cutoff);
    std::fill(beta_.begin(), beta_.end(), beta);
}

// The outputs may be the inputs or the state itself: each channel is read before it is written
void OneEuroFilter::step(std::span<const double> x, double t_e, std::span<double> x_hat, std::span<double> dx_hat) const {
    const double a_d = smoothing_factor(t_e, d_cutoff_);
    for (size_t i = 0; i < x.size(); ++i) {
        const double dx = exponential_smoothing(a_d, (x[i] - x_prev_[i]) / t_e, dx_prev_[i]);
        const double cutoff = min_cutoff_[i] + beta_[i] * std::abs(dx);
        x_hat[i] = exponential_smoothing(smoothing_factor(t_e, cutoff), x[i], x_prev_[i]);
        dx_hat[i] = dx;
    }
}

void OneEuroFilter::filter(std::span<double> values, double t) {
    if (values.size() != x_prev_.size()) throw std::invalid_argument("One Euro Filter: wrong number of channels");
    const double t_e = t - t_prev_;
    // Always advance t_prev_ so a tiny dt doesn't permanently stall the filter
    t_prev_ = t;
    if (!step_s_) {
        // Sub-nanosecond dt: pass-through but keep x_prev_ fresh
        if (t_e > kMinDtS) step(values, t_e, values, dx_prev_);
        std::copy(values.begin(), values.end(), x_prev_.begin());
        return;
    }
    // Commit every whole step elapsed, then return the state advanced by the leftover fraction
    pending_s_ += std::max(t_e, 0.0);
    int steps = kMaxCatchupSteps;
    if (const double whole = pending_s_ / *step_s_; whole < kMaxCatchupSteps + 1) {
        steps = static_cast<int>(whole);
    } else {
        // Long stall (camera dropout, paused thread): don't replay it all
        pending_s_ = steps * *step_s_;
    }
    for (int i = 0; i < steps; ++i) step(values, *step_s_, x_prev_, dx_prev_);
    pending_s_ -= steps * *step_s_;
    if (pending_s_ > kMinDtS) {
        step(values, pending_s_, values, scratch_);
    } else {
        std::copy(x_prev_.begin(), x_prev_.end(), values.begin());
    }
}

std::optional<double> filter_setting(const std::string& text) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double value = 0;
    if (!(in >> value) || !(in >> std::ws).eof()) return std::nullopt;
    return value;
}

}  // namespace etvr
