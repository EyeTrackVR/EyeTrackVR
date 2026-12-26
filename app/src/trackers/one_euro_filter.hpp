// One Euro filter over several channels (one_euro_filter.py, https://github.com/jaantollander/OneEuroFilter, MIT)
#pragma once
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/clock.hpp"

namespace etvr {

struct OneEuroOptions {
    double min_cutoff = 1.0;
    double beta = 0.0;
    double d_cutoff = 1.0;
    // Fixed-step mode: the state advances in whole steps of this many seconds, so it does not depend on the frame rate
    std::optional<double> step_s;
};

// Works in float64. Not thread-safe
class OneEuroFilter {
public:
    // x0: the starting value of every channel. t: now_s() seconds, like in filter()
    explicit OneEuroFilter(std::vector<double> x0, const OneEuroOptions& options = {}, double t = now_s());

    // Replaces values with the filtered ones. Throws std::invalid_argument when the size is not x0's
    void filter(std::span<double> values, double t = now_s());

    // Per channel, writable at any time between calls
    std::span<double> min_cutoff() { return min_cutoff_; }
    std::span<double> beta() { return beta_; }
    // The same values for every channel
    void set_params(double min_cutoff, double beta);

private:
    // One update over t_e seconds from the current state, into x_hat and dx_hat
    void step(std::span<const double> x, double t_e, std::span<double> x_hat, std::span<double> dx_hat) const;

    std::vector<double> min_cutoff_;
    std::vector<double> beta_;
    double d_cutoff_;
    std::vector<double> x_prev_;
    std::vector<double> dx_prev_;
    std::vector<double> scratch_;
    double t_prev_;
    std::optional<double> step_s_;
    double pending_s_ = 0.0;  // fixed-step mode: elapsed time not yet committed as a whole step
};

// The user's cutoff or speed, whatever locale the process runs in. nullopt when it is no number
std::optional<double> filter_setting(const std::string& text);

}  // namespace etvr
