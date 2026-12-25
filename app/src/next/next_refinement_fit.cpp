// The fitting half of next_refinement.hpp
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <utility>

#include "core/log.hpp"
#include "next/next_refinement.hpp"
#include "next/refinement_math.hpp"

namespace etvr::refinement {

namespace {

const log::Logger logger("next_refinement");

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kHoldMargin = 0.1;
constexpr double kKeepIfBelow = 0.95;  // a correction must beat this share of the held-out error without it
constexpr int kMinTargets = 5;
constexpr size_t kMinFramesPerTarget = 3;
constexpr int kAlphas = 11;
double ridge_alpha(int i) { return std::pow(10.0, -3.0 + 0.5 * i); }

constexpr double kClosedMax = 0.35;
constexpr double kClosedMinGap = 0.25;
constexpr double kBrowNeutralMin = 0.05;
constexpr double kBrowNeutralMax = 0.95;
constexpr double kNeutralBlinkFraction = 0.6;
constexpr size_t kNeutralMinFrames = 10;
constexpr double kPupilMinRange = 0.05;
constexpr double kPupilMinLid = 0.25;

using Doubles = std::vector<double>;
using Rows = std::vector<int>;
using Pair = std::array<double, 2>;

// ---- Dense linear algebra, row major. Written as sums of rows so that compilers vectorize it ----

constexpr int kBlock = 48;

// out[0..size) += sum over the rows p of [first, last) of scale(p) * row(p)[0..size)
template <class Scale, class Row>
void add_rows(double* out, int size, int first, int last, const Scale& scale, const Row& row) {
    int p = first;
    for (; p + 4 <= last; p += 4) {
        const double a = scale(p), b = scale(p + 1), c = scale(p + 2), d = scale(p + 3);
        const double *ra = row(p), *rb = row(p + 1), *rc = row(p + 2), *rd = row(p + 3);
        for (int i = 0; i < size; ++i) out[i] += a * ra[i] + b * rb[i] + c * rc[i] + d * rd[i];
    }
    for (; p < last; ++p) {
        const double a = scale(p);
        const double* ra = row(p);
        for (int i = 0; i < size; ++i) out[i] += a * ra[i];
    }
}

// The upper triangle of a becomes U with UᵀU = a. a must be positive definite, else NaNs come out
void cholesky(double* a, int n) {
    const auto update = [&](int row, int first, int last) {
        add_rows(
            a + row * static_cast<size_t>(n) + row, n - row, first, last, [&](int p) { return -a[p * static_cast<size_t>(n) + row]; },
            [&](int p) { return a + p * static_cast<size_t>(n) + row; });
    };
    for (int start = 0; start < n; start += kBlock) {
        const int end = std::min(start + kBlock, n);
        for (int k = start; k < end; ++k) {
            update(k, start, k);
            double* row = a + k * static_cast<size_t>(n);
            const double scale = 1.0 / std::sqrt(row[k]);
            for (int j = k; j < n; ++j) row[j] *= scale;
        }
        for (int k = end; k < n; ++k) update(k, start, end);
    }
}

// The inverse of Uᵀ, a lower triangle: the inverse of UᵀU is its transpose times itself
Doubles inverse_factor(const Doubles& u, int n) {
    const auto width = static_cast<size_t>(n);
    Doubles x(width * width, 0.0);
    const auto update = [&](int row, int first, int last) {
        add_rows(
            x.data() + row * width, last, first, last, [&](int p) { return -u[p * width + row]; },
            [&](int p) { return x.data() + p * width; });
    };
    for (int start = 0; start < n; start += kBlock) {
        const int end = std::min(start + kBlock, n);
        for (int k = start; k < end; ++k) {
            update(k, start, k);
            const double scale = 1.0 / u[k * width + k];
            double* row = x.data() + k * width;
            for (int j = 0; j < k; ++j) row[j] *= scale;
            row[k] = scale;
        }
        for (int k = end; k < n; ++k) update(k, start, end);
    }
    return x;
}

// work(0) .. work(count - 1), on OpenCV's threads
template <class Work>
void parallel(int count, const Work& work) {
    cv::parallel_for_(
        cv::Range(0, count),
        [&](const cv::Range& range) {
            for (int i = range.start; i < range.end; ++i) work(i);
        },
        count);
}

// Solves a x = b in place, with partial pivoting. False when a is singular
bool solve(double* a, double* b, int n, int columns) {
    for (int k = 0; k < n; ++k) {
        int pivot = k;
        for (int i = k + 1; i < n; ++i) {
            if (std::abs(a[i * n + k]) > std::abs(a[pivot * n + k])) pivot = i;
        }
        if (a[pivot * n + k] == 0.0) return false;
        if (pivot != k) {
            std::swap_ranges(a + k * n + k, a + k * n + n, a + pivot * n + k);
            std::swap_ranges(b + k * columns, b + (k + 1) * columns, b + pivot * columns);
        }
        for (int i = k + 1; i < n; ++i) {
            const double factor = a[i * n + k] / a[k * n + k];
            for (int j = k + 1; j < n; ++j) a[i * n + j] -= factor * a[k * n + j];
            for (int j = 0; j < columns; ++j) b[i * columns + j] -= factor * b[k * columns + j];
        }
    }
    for (int k = n - 1; k >= 0; --k) {
        for (int j = 0; j < columns; ++j) {
            for (int i = k + 1; i < n; ++i) b[k * columns + j] -= a[k * n + i] * b[i * columns + j];
            b[k * columns + j] /= a[k * n + k];
        }
    }
    return true;
}

// Mean and deviation of each column; the deviation of a constant one counts as 1
template <class T>
void standardize(const cv::Mat& values, std::vector<T>& mean, std::vector<T>& deviation) {
    const int n = values.rows, d = values.cols;
    mean.assign(d, T(0));
    deviation.assign(d, T(0));
    for (int i = 0; i < n; ++i) {
        const T* row = values.ptr<T>(i);
        for (int j = 0; j < d; ++j) mean[j] += row[j];
    }
    for (T& v : mean) v /= static_cast<T>(n);
    for (int i = 0; i < n; ++i) {
        const T* row = values.ptr<T>(i);
        for (int j = 0; j < d; ++j) deviation[j] += (row[j] - mean[j]) * (row[j] - mean[j]);
    }
    for (T& v : deviation) {
        v = std::sqrt(v / static_cast<T>(n));
        if (!(v > static_cast<T>(1e-6))) v = T(1);
    }
}

// The smallest and largest of each column, 10% of their distance further apart
Range held_range(const std::vector<Pair>& values) {
    Range out;
    for (int i = 0; i < 2; ++i) {
        double low = kInf, high = -kInf;
        for (const Pair& v : values) {
            low = std::min(low, v[i]);
            high = std::max(high, v[i]);
        }
        const double pad = kHoldMargin * (high - low);
        out(0, i) = low - pad;
        out(1, i) = high + pad;
    }
    return out;
}

// ---- The data of one slot ----

struct SlotData {
    std::vector<Pair> z, target;
    Rows group;  // 0 .. groups - 1, in the order of the dot numbers
    int groups = 0;
    cv::Mat features;  // CV_64F, n x d

    int size() const { return static_cast<int>(z.size()); }
    double residual(int row, int i) const { return target[row][i] - z[row][i]; }
};

// The mean over the dots of each dot's mean absolute error
template <class Error>
double per_dot_error(const SlotData& data, const Error& error) {
    Doubles sums(data.groups, 0.0);
    Rows counts(data.groups, 0);
    for (int row = 0; row < data.size(); ++row) {
        sums[data.group[row]] += std::abs(error(row, 0)) + std::abs(error(row, 1));
        ++counts[data.group[row]];
    }
    double total = 0.0;
    for (int g = 0; g < data.groups; ++g) total += sums[g] / (2 * counts[g]);
    return total / data.groups;
}

// ---- L1: ridge on the features beside an unpenalized affine part, solved in the space of the frames ----

class L1Kernel {
public:
    explicit L1Kernel(const SlotData& data) : data_(data) {
        const int n = data.size(), d = data.features.cols;
        standardize(data.features, mu_, sd_);
        columns_.create(d, n, CV_64F);
        for (int i = 0; i < n; ++i) {
            const double* row = data.features.ptr<double>(i);
            for (int j = 0; j < d; ++j) columns_.at<double>(j, i) = (row[j] - mu_[j]) / sd_[j];
        }
        gram_.create(n, n, CV_64F);
        gram_.setTo(0.0);
        for (int start = 0; start < d; start += kBlock) {
            const int end = std::min(start + kBlock, d);
            for (int i = 0; i < n; ++i) {
                add_rows(
                    gram_.ptr<double>(i) + i, n - i, start, end, [&](int p) { return columns_.at<double>(p, i); },
                    [&](int p) { return columns_.ptr<double>(p) + i; });
            }
        }
        cv::completeSymm(gram_);
    }

    // The frames of one fit
    struct Part {
        Rows rows;
        cv::Mat gram;       // m x m
        cv::Mat affine;     // m x 3
        cv::Mat inverse;    // 3 x m, of affine
        cv::Mat reduced;    // gram without what the affine part explains
        double energy = 1;  // the mean squared length of a frame's features
    };
    Part part(Rows rows) const {
        Part p;
        const int m = static_cast<int>(rows.size());
        p.gram.create(m, m, CV_64F);
        p.affine.create(m, 3, CV_64F);
        double trace = 0.0;
        for (int i = 0; i < m; ++i) {
            const double* from = gram_.ptr<double>(rows[i]);
            double* to = p.gram.ptr<double>(i);
            for (int j = 0; j < m; ++j) to[j] = from[rows[j]];
            trace += to[i];
            const Pair& z = data_.z[rows[i]];
            double* x = p.affine.ptr<double>(i);
            x[0] = z[0];
            x[1] = z[1];
            x[2] = 1.0;
        }
        if (trace != 0.0) p.energy = trace / m;
        p.inverse = pseudo_inverse(p.affine);
        // (I - H) K (I - H) with H = affine * inverse
        const cv::Mat explained = p.inverse * p.gram;  // 3 x m
        const cv::Mat middle = explained * p.inverse.t() * p.affine.t() - explained;
        p.reduced = p.gram.clone();
        for (int i = 0; i < m; ++i) {
            const double* x = p.affine.ptr<double>(i);
            double* row = p.reduced.ptr<double>(i);
            for (int k = 0; k < 3; ++k) {
                const double* q = middle.ptr<double>(k);
                for (int j = 0; j < m; ++j) row[j] += x[k] * q[j];
            }
            for (int j = 0; j < m; ++j) {
                for (int k = 0; k < 3; ++k) row[j] -= explained.at<double>(k, i) * p.affine.at<double>(j, k);
            }
        }
        p.rows = std::move(rows);
        return p;
    }

    struct Solution {
        double lambda = 0.0;
        Doubles factor;  // factorᵀ factor is the inverse of reduced + lambda
    };
    static Solution solve_for(const Part& p, double alpha) {
        const int m = p.gram.rows;
        Solution s;
        s.lambda = alpha * p.energy;
        Doubles a(p.reduced.begin<double>(), p.reduced.end<double>());
        for (int i = 0; i < m; ++i) a[i * static_cast<size_t>(m) + i] += s.lambda;
        cholesky(a.data(), m);
        s.factor = inverse_factor(a, m);
        return s;
    }

    // What each frame's step would be if its dot had not been fitted, one per row of the part
    std::vector<Pair> leave_one_dot_out(const Part& p, const Solution& s) const {
        const int m = p.gram.rows;
        const auto width = static_cast<size_t>(m);
        std::vector<Pair> residual(m);
        for (int i = 0; i < m; ++i) residual[i] = {data_.residual(p.rows[i], 0), data_.residual(p.rows[i], 1)};
        const std::vector<Pair> dual = apply_inverse(s, residual);
        const std::vector<Pair> affine = project(p, residual);

        std::vector<Rows> dots(data_.groups);
        for (int i = 0; i < m; ++i) dots[data_.group[p.rows[i]]].push_back(i);
        std::vector<Pair> out(m);
        for (const Rows& dot : dots) {
            const int size = static_cast<int>(dot.size());
            if (!size) continue;
            // left = I - S, S the part of the hat matrix that this dot has on itself
            Doubles left(static_cast<size_t>(size) * size, 0.0), picked(size);
            for (int row = dot.front(); row < m; ++row) {
                const double* factor = s.factor.data() + row * width;
                for (int i = 0; i < size; ++i) picked[i] = factor[dot[i]];
                for (int i = 0; i < size; ++i) {
                    for (int j = 0; j < size; ++j) left[i * size + j] += picked[i] * picked[j];
                }
            }
            Doubles right(2 * static_cast<size_t>(size));
            for (int i = 0; i < size; ++i) {
                for (int j = 0; j < size; ++j) {
                    double hat = 0.0;
                    for (int k = 0; k < 3; ++k) hat += p.affine.at<double>(dot[i], k) * p.inverse.at<double>(k, dot[j]);
                    left[i * size + j] = s.lambda * left[i * size + j] - hat;
                }
                for (int c = 0; c < 2; ++c) right[2 * i + c] = s.lambda * dual[dot[i]][c] - affine[dot[i]][c];
            }
            const bool solved = solve(left.data(), right.data(), size, 2);
            for (int i = 0; i < size; ++i) {
                for (int c = 0; c < 2; ++c) {
                    out[dot[i]][c] = solved ? clip(residual[dot[i]][c] - right[2 * i + c], -kMaxGazeDz, kMaxGazeDz)
                                            : std::numeric_limits<double>::quiet_NaN();
                }
            }
        }
        return out;
    }

    struct Weights {
        std::vector<Pair> frames;    // per row of the part; the features' weights are their sum over the frames
        std::array<Pair, 3> affine;  // for z x, z y and 1
    };
    Weights weights(const Part& p, const Solution& s) const {
        const int m = p.gram.rows;
        std::vector<Pair> residual(m);
        for (int i = 0; i < m; ++i) residual[i] = {data_.residual(p.rows[i], 0), data_.residual(p.rows[i], 1)};
        Weights w;
        w.frames = without_affine(p, apply_inverse(s, without_affine(p, residual)));
        for (int i = 0; i < m; ++i) {
            const double* gram = p.gram.ptr<double>(i);
            for (int c = 0; c < 2; ++c) {
                double sum = 0.0;
                for (int j = 0; j < m; ++j) sum += gram[j] * w.frames[j][c];
                residual[i][c] -= sum;
            }
        }
        w.affine = times_inverse(p, residual);
        return w;
    }
    // The step of a frame that need not be in the part
    Pair predict(const Part& p, const Weights& w, int row) const {
        const Pair& z = data_.z[row];
        const double* gram = gram_.ptr<double>(row);
        Pair out;
        for (int c = 0; c < 2; ++c) {
            double sum = z[0] * w.affine[0][c] + z[1] * w.affine[1][c] + w.affine[2][c];
            for (size_t i = 0; i < p.rows.size(); ++i) sum += gram[p.rows[i]] * w.frames[i][c];
            out[c] = clip(sum, -kMaxGazeDz, kMaxGazeDz);
        }
        return out;
    }
    // For a part of all frames
    ResidualAdapter adapter(const Weights& w) const {
        const int n = data_.size(), d = data_.features.cols;
        ResidualAdapter out;
        out.b = {w.affine[2][0], w.affine[2][1]};
        out.A = cv::Matx22d(w.affine[0][0], w.affine[0][1], w.affine[1][0], w.affine[1][1]);
        out.mu = cv::Mat(1, d, CV_64F, const_cast<double*>(mu_.data())).clone();
        out.sd = cv::Mat(1, d, CV_64F, const_cast<double*>(sd_.data())).clone();
        out.U = cv::Mat::zeros(d, 2, CV_64F);
        std::vector<Pair> terms(n, Pair{0.0, 0.0});
        for (int j = 0; j < d; ++j) {
            const double* column = columns_.ptr<double>(j);
            double* u = out.U.ptr<double>(j);
            for (int i = 0; i < n; ++i) {
                u[0] += column[i] * w.frames[i][0];
                u[1] += column[i] * w.frames[i][1];
            }
            for (int i = 0; i < n; ++i) {
                terms[i][0] += column[i] * u[0];
                terms[i][1] += column[i] * u[1];
            }
        }
        out.f_range = held_range(terms);
        std::vector<Pair> medians;
        for (int g = 0; g < data_.groups; ++g) {
            Doubles x, y;
            for (int i = 0; i < n; ++i) {
                if (data_.group[i] != g) continue;
                x.push_back(data_.z[i][0]);
                y.push_back(data_.z[i][1]);
            }
            medians.push_back({median(std::move(x)), median(std::move(y))});
        }
        out.x_range = held_range(medians);
        return out;
    }

private:
    static cv::Mat pseudo_inverse(const cv::Mat& x) {
        cv::Mat s, u, vt;
        cv::SVD::compute(x, s, u, vt);
        const double cutoff = 1e-15 * s.at<double>(0);
        cv::Mat out = cv::Mat::zeros(x.cols, x.rows, CV_64F);
        for (int k = 0; k < s.rows; ++k) {
            if (s.at<double>(k) > cutoff) out += vt.row(k).t() * u.col(k).t() / s.at<double>(k);
        }
        return out;
    }
    static std::array<Pair, 3> times_inverse(const Part& p, const std::vector<Pair>& v) {
        std::array<Pair, 3> out{};
        for (int k = 0; k < 3; ++k) {
            const double* row = p.inverse.ptr<double>(k);
            for (size_t i = 0; i < v.size(); ++i) {
                out[k][0] += row[i] * v[i][0];
                out[k][1] += row[i] * v[i][1];
            }
        }
        return out;
    }
    // The part of v that an affine function of z explains
    static std::vector<Pair> project(const Part& p, const std::vector<Pair>& v) {
        const std::array<Pair, 3> w = times_inverse(p, v);
        std::vector<Pair> out(v.size());
        for (size_t i = 0; i < v.size(); ++i) {
            const double* x = p.affine.ptr<double>(static_cast<int>(i));
            for (int c = 0; c < 2; ++c) out[i][c] = x[0] * w[0][c] + x[1] * w[1][c] + x[2] * w[2][c];
        }
        return out;
    }
    static std::vector<Pair> without_affine(const Part& p, std::vector<Pair> v) {
        const std::vector<Pair> explained = project(p, v);
        for (size_t i = 0; i < v.size(); ++i) {
            for (int c = 0; c < 2; ++c) v[i][c] -= explained[i][c];
        }
        return v;
    }
    static std::vector<Pair> apply_inverse(const Solution& s, const std::vector<Pair>& v) {
        const size_t m = v.size();
        std::vector<Pair> out(m, Pair{0.0, 0.0});
        for (size_t i = 0; i < m; ++i) {
            const double* row = s.factor.data() + i * m;
            Pair sum{0.0, 0.0};
            for (size_t j = 0; j <= i; ++j) {
                sum[0] += row[j] * v[j][0];
                sum[1] += row[j] * v[j][1];
            }
            for (size_t j = 0; j <= i; ++j) {
                out[j][0] += row[j] * sum[0];
                out[j][1] += row[j] * sum[1];
            }
        }
        return out;
    }

    const SlotData& data_;
    Doubles mu_, sd_;
    cv::Mat columns_;  // the standardized features, d x n
    cv::Mat gram_;     // n x n
};

Rows all_rows(int n) {
    Rows rows(n);
    std::iota(rows.begin(), rows.end(), 0);
    return rows;
}

std::optional<ResidualAdapter> fit_residual(const SlotData& data, const std::optional<L1Kernel>& kernel, FitReport& report) {
    report.frames = data.size();
    report.targets = data.groups;
    double total = 0.0;
    for (int i = 0; i < data.size(); ++i) total += std::abs(data.residual(i, 0)) + std::abs(data.residual(i, 1));
    report.loto_none = data.size() ? total / (2 * data.size()) : kInf;
    if (!kernel) return std::nullopt;

    report.loto_none = per_dot_error(data, [&](int row, int c) { return data.residual(row, c); });
    const L1Kernel::Part part = kernel->part(all_rows(data.size()));
    std::array<double, kAlphas> errors{};
    std::array<L1Kernel::Weights, kAlphas> weights;
    parallel(kAlphas, [&](int i) {
        const L1Kernel::Solution solution = L1Kernel::solve_for(part, ridge_alpha(i));
        const std::vector<Pair> held = kernel->leave_one_dot_out(part, solution);
        errors[i] = per_dot_error(data, [&](int row, int c) { return held[row][c] - data.residual(row, c); });
        weights[i] = kernel->weights(part, solution);
    });
    report.loto_l1 = kInf;
    int best = -1;
    for (int i = 0; i < kAlphas; ++i) {
        if (!(errors[i] < *report.loto_l1)) continue;
        report.loto_l1 = errors[i];
        report.alpha = ridge_alpha(i);
        best = i;
    }
    if (best < 0 || !(*report.loto_l1 <= kKeepIfBelow * report.loto_none)) return std::nullopt;
    report.kind = "l1";
    return kernel->adapter(weights[best]);
}

// ---- L3: channels to 4 maps, their means on a 3 x 3 grid, and a hidden layer ----

constexpr int kTapRank = 12;
constexpr int kWidth = 4;
constexpr int kGrid = 3;
constexpr int kHidden = 16;
constexpr int kSteps = 150;
constexpr double kLearningRate = 0.03;
constexpr float kDecay = 1e-3f;
constexpr float kHuberDelta = 0.05f;
constexpr int kFolds = 4;
constexpr double kL3KeepIfBelow = 0.9;

// numpy.random.default_rng(0).normal(size=80): 2 rows of the hidden layer's weights, then kTapRank rows of the first layer's
constexpr std::array<double, (2 * kHidden) + kTapRank * kWidth> kInitialNormals = {
    0.1257302210933933,   -0.1321048632913019,  0.6404226504432821,   0.10490011715303971, -0.535669373161111,    0.36159505490948474,
    1.3040000451301372,   0.9470809631292422,   -0.7037352358069926,  -1.2654214710460525, -0.6232744625373522,   0.0413259793472436,
    -2.3250307746388343,  -0.21879166393254573, -1.2459109472530652,  -0.7322673547034516, -0.5442589828573099,   -0.31630015636915454,
    0.4116305363741328,   1.0425133694426776,   -0.12853466294403426, 1.3664634705496859,  -0.6651946734866135,   0.3515100700930197,
    0.9034701816518086,   0.09401229776087457,  -0.7434992493538084,  -0.9217253762584194, -0.45772582566733916,  0.2201951234700494,
    -1.009618183538736,   -0.20917557487171307, -0.15922500991447772, 0.5408455846858077,  0.2146591225063409,    0.3553727090399214,
    -0.6538286094183394,  -0.12961363369276946, 0.7839754700613295,   1.4934311452207607,  -1.2590655321041202,   1.5139237747390626,
    1.3458754237823045,   0.7813114007004275,   0.2644556303293035,   -0.3139228145364278, 1.4580206835369587,    1.9602583164499647,
    1.801634869866125,    1.31510376473437,     0.357380410658956,    -1.2083186322821715, -0.004454133120083229, 0.6564749350763358,
    -1.2883614637495544,  0.39512206018200824,  0.42986369482223,     0.6960427239628685,  -1.184117966757189,    -0.6617025720390349,
    -0.43643524714322124, -1.169801907772864,   1.739367877130134,    -0.4959107284421519, 0.3289696294602021,    -0.258572545473924,
    1.5834728788021222,   1.3203609870818391,   0.6333526228249152,   -2.2035098806466507, 0.05202897425988651,   0.6836861907765345,
    1.0039615758421696,   -0.6179070447076008,  1.8220113633283233,   -1.3204309700132935, -0.6615280218152191,   0.9350499881140221,
    0.049054613825311656, 2.002392583645255,
};

// The random bits of numpy.random.default_rng(0): PCG64, a 128 bit generator, kept in two halves
class NumpyRandom0 {
public:
    // Generator.permutation(n)
    Rows permutation(int n) {
        Rows out = all_rows(n);
        for (int i = n - 1; i > 0; --i) {
            uint32_t mask = static_cast<uint32_t>(i);
            for (int shift = 1; shift < 32; shift *= 2) mask |= mask >> shift;
            uint32_t j = next() & mask;
            while (j > static_cast<uint32_t>(i)) j = next() & mask;
            std::swap(out[i], out[j]);
        }
        return out;
    }

private:
    uint32_t next() {
        if (spare_) return *std::exchange(spare_, std::nullopt);
        // state = state * multiplier + increment
        constexpr uint64_t kMulHigh = 0x2360ed051fc65da4, kMulLow = 0x4385df649fccf645;
        constexpr uint64_t kIncHigh = 0x418ddadb3af71a82, kIncLow = 0x588133bc447873a9;
        const uint64_t a = low_ & 0xffffffff, b = low_ >> 32, c = kMulLow & 0xffffffff, d = kMulLow >> 32;
        const uint64_t middle = (a * c >> 32) + (a * d & 0xffffffff) + b * c;  // cannot overflow
        const uint64_t carry = b * d + (a * d >> 32) + (middle >> 32);
        high_ = carry + high_ * kMulLow + low_ * kMulHigh + kIncHigh;
        low_ = low_ * kMulLow + kIncLow;
        if (low_ < kIncLow) ++high_;
        const uint64_t mixed = high_ ^ low_;
        const int turn = static_cast<int>(high_ >> 58);
        const uint64_t value = turn ? mixed >> turn | mixed << (64 - turn) : mixed;
        spare_ = static_cast<uint32_t>(value >> 32);
        return static_cast<uint32_t>(value);
    }

    uint64_t high_ = 0x1aa1b5345996452d, low_ = 0x09585eb7a69561e3;
    std::optional<uint32_t> spare_;
};

struct PoolWeight {
    int cell, site;
    float weight;
};
std::vector<PoolWeight> pool_weights(int height, int width) {
    const int rows = std::min(kGrid, height), columns = std::min(kGrid, width);
    std::vector<PoolWeight> out;
    for (int i = 0; i < rows; ++i) {
        const int y0 = i * height / rows, y1 = ((i + 1) * height + rows - 1) / rows;
        for (int j = 0; j < columns; ++j) {
            const int x0 = j * width / columns, x1 = ((j + 1) * width + columns - 1) / columns;
            const auto weight = static_cast<float>(1.0 / ((y1 - y0) * (x1 - x0)));
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) out.push_back({i * columns + j, y * width + x, weight});
            }
        }
    }
    return out;
}

// The taps standardized and projected on their strongest channel mixes
struct ReducedTaps {
    int eyes = 0, sites = 0, rank = 0;
    std::vector<float> values;  // frames x eyes x sites x rank
    cv::Mat mu, sd;             // CV_32F, 1 x channels
    cv::Mat projection;         // CV_32F, channels x rank

    const float* frame(int i) const { return values.data() + static_cast<size_t>(i) * eyes * sites * rank; }
};

ReducedTaps reduce_taps(const cv::Mat& taps) {
    const int channels = taps.size[2];
    ReducedTaps out;
    out.eyes = taps.size[1];
    out.sites = taps.size[3] * taps.size[4];
    out.rank = std::min(kTapRank, channels);
    const int blocks = taps.size[0] * out.eyes;  // each is channels x sites
    const int rows = blocks * out.sites;

    cv::Mat flat(rows, channels, CV_32F);
    for (int b = 0; b < blocks; ++b) {
        const float* from = taps.ptr<float>() + static_cast<size_t>(b) * channels * out.sites;
        for (int s = 0; s < out.sites; ++s) {
            float* to = flat.ptr<float>(b * out.sites + s);
            for (int c = 0; c < channels; ++c) to[c] = from[c * out.sites + s];
        }
    }
    std::vector<float> mu, sd;
    standardize(flat, mu, sd);
    cv::Mat covariance = cv::Mat::zeros(channels, channels, CV_64F);
    cv::Mat partial(channels, channels, CV_32F);
    for (int start = 0; start < rows; start += out.sites) {
        partial.setTo(0.0f);
        for (int i = start; i < start + out.sites; ++i) {
            float* row = flat.ptr<float>(i);
            for (int c = 0; c < channels; ++c) row[c] = (row[c] - mu[c]) / sd[c];
            for (int a = 0; a < channels; ++a) {
                const float x = row[a];
                float* sums = partial.ptr<float>(a);
                for (int c = a; c < channels; ++c) sums[c] += x * row[c];
            }
        }
        for (int a = 0; a < channels; ++a) {
            const float* sums = partial.ptr<float>(a);
            double* total = covariance.ptr<double>(a);
            for (int c = a; c < channels; ++c) total[c] += sums[c];
        }
    }
    covariance /= std::max(rows, 1);
    cv::completeSymm(covariance);
    cv::Mat variances, directions;  // the largest first, one per row
    cv::eigen(covariance, variances, directions);

    out.projection.create(channels, out.rank, CV_32F);
    for (int k = 0; k < out.rank; ++k) {
        const double* direction = directions.ptr<double>(k);
        // A direction has no sign of its own: its largest part is made positive, so that every library gives the same fit
        const double largest =
            *std::max_element(direction, direction + channels, [](double a, double b) { return std::abs(a) < std::abs(b); });
        const double scale = std::copysign(1.0, largest) / std::sqrt(std::max(variances.at<double>(k), 1e-6));
        for (int c = 0; c < channels; ++c) out.projection.at<float>(c, k) = static_cast<float>(direction[c] * scale);
    }
    out.values.assign(static_cast<size_t>(rows) * out.rank, 0.0f);
    for (int i = 0; i < rows; ++i) {
        const float* row = flat.ptr<float>(i);
        float* to = out.values.data() + static_cast<size_t>(i) * out.rank;
        for (int c = 0; c < channels; ++c) {
            const float* p = out.projection.ptr<float>(c);
            for (int k = 0; k < out.rank; ++k) to[k] += row[c] * p[k];
        }
    }
    out.mu = cv::Mat(mu, true).reshape(1, 1);
    out.sd = cv::Mat(sd, true).reshape(1, 1);
    return out;
}

// The network of one fold and its training. Its weights lie one after the other in one array
class SpatialNet {
public:
    SpatialNet(const ReducedTaps& taps, const std::vector<PoolWeight>& pool)
        : taps_(taps),
          pool_(pool),
          cells_(pool.back().cell + 1),
          inputs_(taps.eyes * cells_ * kWidth + 2),
          c_(taps.rank * kWidth),
          w2_(c_ + kWidth),
          b2_(w2_ + inputs_ * kHidden),
          w3_(b2_ + kHidden),
          b3_(w3_ + kHidden * 2),
          theta_(b3_ + 2, 0.0f),
          grad_(theta_.size()),
          w2_columns_(static_cast<size_t>(inputs_) * kHidden),
          value_(static_cast<size_t>(taps.eyes) * taps.sites * kWidth),
          slope_(value_.size()),
          input_(inputs_),
          back_(inputs_) {
        for (int i = 0; i < 2 * kHidden; ++i) theta_[w2_ + (inputs_ - 2) * kHidden + i] = static_cast<float>(kInitialNormals[i]);
        const double scale = std::sqrt(2.0 / taps.rank);
        for (int i = 0; i < c_; ++i) theta_[i] = static_cast<float>(kInitialNormals[2 * kHidden + i] * scale);
        initial_ = theta_;
    }

    // z and target: a pair per frame. weights: per frame, 0 leaves it out
    void train(const std::vector<float>& z, const std::vector<float>& target, const std::vector<float>& weights) {
        constexpr double kBeta1 = 0.9, kBeta2 = 0.999;
        std::vector<float> momentum(theta_.size(), 0.0f), variance(theta_.size(), 0.0f);
        for (int step = 1; step <= kSteps; ++step) {
            std::fill(grad_.begin(), grad_.end(), 0.0f);
            for (int i = 0; i < inputs_; ++i) {
                for (int j = 0; j < kHidden; ++j) w2_columns_[static_cast<size_t>(j) * inputs_ + i] = theta_[w2_ + i * kHidden + j];
            }
            for (size_t frame = 0; frame < weights.size(); ++frame) {
                if (weights[frame] == 0.0f) continue;
                std::array<float, 2> d = forward(static_cast<int>(frame), &z[2 * frame]);
                for (int c = 0; c < 2; ++c) {
                    const float e = z[2 * frame + c] + d[c] - target[2 * frame + c];
                    d[c] = (std::abs(e) < kHuberDelta ? e / kHuberDelta : std::copysign(1.0f, e)) * weights[frame];
                }
                backward(static_cast<int>(frame), d);
            }
            const auto rate = static_cast<float>(kLearningRate * (0.1 + 0.45 * (1.0 + std::cos(3.14159265358979323846 * step / kSteps))));
            const auto scale1 = static_cast<float>(1.0 - std::pow(kBeta1, step)), scale2 = static_cast<float>(1.0 - std::pow(kBeta2, step));
            constexpr auto b1 = static_cast<float>(kBeta1), a1 = static_cast<float>(1.0 - kBeta1);
            constexpr auto b2 = static_cast<float>(kBeta2), a2 = static_cast<float>(1.0 - kBeta2);
            for (size_t i = 0; i < theta_.size(); ++i) {
                const float g = grad_[i] + 2.0f * kDecay * (theta_[i] - initial_[i]);
                momentum[i] = b1 * momentum[i] + a1 * g;
                variance[i] = b2 * variance[i] + a2 * g * g;
                theta_[i] -= rate * (momentum[i] / scale1) / (std::sqrt(variance[i] / scale2) + 1e-8f);
            }
        }
    }

    // The step for a frame
    std::array<float, 2> forward(int frame, const float* z) {
        const int sites = taps_.eyes * taps_.sites, rank = taps_.rank;
        const float* x = taps_.frame(frame);
        const float* v = theta_.data();
        for (int s = 0; s < sites; ++s, x += rank) {
            float a[kWidth];
            std::copy_n(theta_.data() + c_, kWidth, a);
            for (int k = 0; k < rank; ++k) {
                for (int r = 0; r < kWidth; ++r) a[r] += x[k] * v[k * kWidth + r];
            }
            activate(a, value_.data() + s * kWidth, slope_.data() + s * kWidth, kWidth);
        }
        std::fill(input_.begin(), input_.end(), 0.0f);
        for (int eye = 0; eye < taps_.eyes; ++eye) {
            for (const PoolWeight& p : pool_) {
                const float* from = value_.data() + (eye * taps_.sites + p.site) * kWidth;
                float* to = input_.data() + (eye * cells_ + p.cell) * kWidth;
                for (int r = 0; r < kWidth; ++r) to[r] += p.weight * from[r];
            }
        }
        input_[inputs_ - 2] = z[0];
        input_[inputs_ - 1] = z[1];
        float a[kHidden];
        std::copy_n(theta_.data() + b2_, kHidden, a);
        for (int i = 0; i < inputs_; ++i) {
            const float* w = theta_.data() + w2_ + i * kHidden;
            for (int j = 0; j < kHidden; ++j) a[j] += input_[i] * w[j];
        }
        activate(a, hidden_.data(), hidden_slope_.data(), kHidden);
        std::array<float, 2> out{theta_[b3_], theta_[b3_ + 1]};
        for (int j = 0; j < kHidden; ++j) {
            out[0] += hidden_[j] * theta_[w3_ + 2 * j];
            out[1] += hidden_[j] * theta_[w3_ + 2 * j + 1];
        }
        return out;
    }

    SpatialAdapter adapter() const {
        SpatialAdapter out;
        out.mu = taps_.mu;
        out.sd = taps_.sd;
        const auto matrix = [&](int at, int rows, int cols) {
            return cv::Mat(rows, cols, CV_32F, const_cast<float*>(theta_.data() + at)).clone();
        };
        out.W1 = taps_.projection * matrix(0, taps_.rank, kWidth);
        out.c = matrix(c_, 1, kWidth);
        out.W2 = matrix(w2_, inputs_, kHidden);
        out.b2 = matrix(b2_, 1, kHidden);
        out.W3 = matrix(w3_, kHidden, 2);
        out.b3 = matrix(b3_, 1, 2);
        out.grid = kGrid;
        return out;
    }

private:
    // hardswish and its slope
    static void activate(const float* a, float* value, float* slope, int count) {
        for (int i = 0; i < count; ++i) {
            const float c = std::min(std::max(a[i] + 3.0f, 0.0f), 6.0f);
            value[i] = a[i] * c / 6.0f;
            slope[i] = (c + (std::abs(a[i]) < 3.0f ? a[i] : 0.0f)) / 6.0f;
        }
    }

    // Adds the gradients of the frame that forward() just ran, d being the loss's slope for its step
    void backward(int frame, const std::array<float, 2>& d) {
        float* g = grad_.data();
        float da[kHidden];
        for (int j = 0; j < kHidden; ++j) {
            g[w3_ + 2 * j] += hidden_[j] * d[0];
            g[w3_ + 2 * j + 1] += hidden_[j] * d[1];
            da[j] = (d[0] * theta_[w3_ + 2 * j] + d[1] * theta_[w3_ + 2 * j + 1]) * hidden_slope_[j];
            g[b2_ + j] += da[j];
        }
        g[b3_] += d[0];
        g[b3_ + 1] += d[1];
        for (int i = 0; i < inputs_; ++i) {
            float* w = g + w2_ + i * kHidden;
            for (int j = 0; j < kHidden; ++j) w[j] += input_[i] * da[j];
        }
        std::fill(back_.begin(), back_.end(), 0.0f);
        for (int j = 0; j < kHidden; ++j) {
            const float* w = w2_columns_.data() + static_cast<size_t>(j) * inputs_;
            for (int i = 0; i < inputs_; ++i) back_[i] += da[j] * w[i];
        }
        // value_ is not needed any more: it takes the slopes of the loss for the 4 maps
        std::fill(value_.begin(), value_.end(), 0.0f);
        for (int eye = 0; eye < taps_.eyes; ++eye) {
            for (const PoolWeight& p : pool_) {
                const float* from = back_.data() + (eye * cells_ + p.cell) * kWidth;
                float* to = value_.data() + (eye * taps_.sites + p.site) * kWidth;
                for (int r = 0; r < kWidth; ++r) to[r] += p.weight * from[r];
            }
        }
        const int rank = taps_.rank;
        const float* x = taps_.frame(frame);
        for (int s = 0; s < taps_.eyes * taps_.sites; ++s, x += rank) {
            float a[kWidth];
            for (int r = 0; r < kWidth; ++r) {
                a[r] = value_[s * kWidth + r] * slope_[s * kWidth + r];
                g[c_ + r] += a[r];
            }
            for (int k = 0; k < rank; ++k) {
                for (int r = 0; r < kWidth; ++r) g[k * kWidth + r] += x[k] * a[r];
            }
        }
    }

    const ReducedTaps& taps_;
    const std::vector<PoolWeight>& pool_;
    const int cells_, inputs_;
    const int c_, w2_, b2_, w3_, b3_;  // where each part starts; the first layer's weights are at 0
    std::vector<float> theta_, initial_, grad_;
    std::vector<float> w2_columns_;  // the hidden layer's weights, transposed
    // Of the last forward()
    std::vector<float> value_, slope_, input_, back_;
    std::array<float, kHidden> hidden_{}, hidden_slope_{};
};

// alpha: of the L1 fit that L3 goes on top of, nullopt for none
SpatialAdapter fit_spatial(const SlotData& data, const L1Kernel* kernel, const cv::Mat& taps, std::optional<double> alpha,
                           FitReport& report) {
    const int n = data.size();
    const int folds = std::min(kFolds, data.groups);
    Rows fold_of(data.groups);
    const Rows order = NumpyRandom0().permutation(data.groups);
    for (int j = 0; j < data.groups; ++j) fold_of[order[j]] = j % folds;
    // One network per fold, trained without it, and a last one on everything
    const auto in_training = [&](int net, int row) { return net == folds || fold_of[data.group[row]] != net; };

    std::vector<std::vector<Pair>> z_in(folds + 1, data.z);
    if (alpha) {
        parallel(folds + 1, [&](int net) {
            Rows rows;
            for (int i = 0; i < n; ++i) {
                if (in_training(net, i)) rows.push_back(i);
            }
            const L1Kernel::Part part = kernel->part(std::move(rows));
            const L1Kernel::Solution solution = L1Kernel::solve_for(part, *alpha);
            const std::vector<Pair> steps = kernel->leave_one_dot_out(part, solution);
            for (size_t i = 0; i < steps.size(); ++i) {
                for (int c = 0; c < 2; ++c) z_in[net][part.rows[i]][c] += steps[i][c];
            }
            if (net == folds) return;
            const L1Kernel::Weights weights = kernel->weights(part, solution);
            for (int i = 0; i < n; ++i) {
                if (in_training(net, i)) continue;
                const Pair step = kernel->predict(part, weights, i);
                for (int c = 0; c < 2; ++c) z_in[net][i][c] += step[c];
            }
        });
    }

    Rows counts(data.groups, 0);
    for (const int g : data.group) ++counts[g];
    const auto flat = [](const std::vector<Pair>& pairs) {
        std::vector<float> out;
        out.reserve(2 * pairs.size());
        for (const Pair& p : pairs) out.insert(out.end(), {static_cast<float>(p[0]), static_cast<float>(p[1])});
        return out;
    };
    const std::vector<float> target = flat(data.target);
    const ReducedTaps reduced = reduce_taps(taps);
    const std::vector<PoolWeight> pool = pool_weights(taps.size[3], taps.size[4]);
    std::vector<std::vector<Pair>> steps(folds + 1, std::vector<Pair>(n));
    SpatialAdapter adapter;
    parallel(folds + 1, [&](int net) {
        Doubles weights(n);
        double total = 0.0;
        for (int i = 0; i < n; ++i) total += weights[i] = in_training(net, i) ? 1.0 / counts[data.group[i]] : 0.0;
        std::vector<float> scaled(n);
        for (int i = 0; i < n; ++i) scaled[i] = static_cast<float>(weights[i] / total);
        const std::vector<float> z = flat(z_in[net]);
        SpatialNet model(reduced, pool);
        model.train(z, target, scaled);
        for (int i = 0; i < n; ++i) {
            const std::array<float, 2> step = model.forward(i, &z[2 * i]);
            steps[net][i] = {step[0], step[1]};
        }
        if (net == folds) adapter = model.adapter();
    });

    const auto held_out = [&](bool with_l3) {
        return per_dot_error(data, [&](int row, int c) {
            const int net = fold_of[data.group[row]];
            const double z = data.z[row][c];
            const double refined = z_in[net][row][c] + (with_l3 ? steps[net][row][c] : 0.0);
            return z + clip(refined - z, -kMaxGazeDz, kMaxGazeDz) - data.target[row][c];
        });
    };
    report.cv_base = held_out(false);
    report.cv_l3 = held_out(true);
    adapter.d_range = held_range(steps[folds]);
    return adapter;
}

// ---- Frames to slots ----

std::span<const int> slot_eyes(GazeSlot slot) {
    static constexpr int kEyes[] = {0, 1};
    if (slot == GazeSlot::Fused) return kEyes;
    return std::span<const int>(kEyes).subspan(slot == GazeSlot::MonoL ? 0 : 1, 1);
}
size_t slot_column(GazeSlot slot) { return 6 + 2 * static_cast<size_t>(slot); }

bool same_shape(const cv::Mat& tap, const std::array<int, 3>& shape) {
    return tap.dims == 4 && tap.size[1] == shape[0] && tap.size[2] == shape[1] && tap.size[3] == shape[2];
}

// Frames with a closed or absent eye say nothing about gaze
std::vector<const PassRecord*> usable_frames(const std::vector<PassRecord>& frames, GazeSlot slot) {
    std::vector<const PassRecord*> out;
    for (const PassRecord& frame : frames) {
        bool ok = frame.vec.size() >= slot_column(slot) + 2 && !frame.feat.empty();
        for (const int eye : slot_eyes(slot)) {
            const EyeId id = eye == 0 ? EyeId::Left : EyeId::Right;
            ok = ok && frame.valid[id] && frame.lid(id) >= kGazeMinLid;
        }
        if (ok && (out.empty() || frame.feat.cols == out.front()->feat.cols)) out.push_back(&frame);
    }
    return out;
}

double percentile(Doubles values, double percent) {
    std::sort(values.begin(), values.end());
    const double at = percent / 100.0 * static_cast<double>(values.size() - 1);
    const auto below = static_cast<size_t>(at);
    const double low = values[below], high = values[std::min(below + 1, values.size() - 1)];
    const double t = at - static_cast<double>(below);
    return t < 0.5 ? low + (high - low) * t : high - (high - low) * (1.0 - t);
}

std::optional<double> finite_median(Doubles values) {
    std::erase_if(values, [](double v) { return !std::isfinite(v); });
    if (values.empty()) return std::nullopt;
    return median(std::move(values));
}

std::optional<EyeExpressionRefinement> fit_expression_eye(const StepFrames& steps, EyeId eye) {
    const size_t base = eye == EyeId::Left ? 0 : 3;
    const auto rows = [&](const char* step) {
        std::vector<const PassRecord*> out;
        if (const auto it = steps.find(step); it != steps.end()) {
            for (const PassRecord& frame : it->second) {
                if (frame.valid[eye]) out.push_back(&frame);
            }
        }
        return out;
    };

    struct Neutral {
        double brow, lid;
        cv::Point2d gaze;
    };
    std::vector<Neutral> neutral;
    for (const PassRecord* frame : rows(kStepNeutral)) {
        const Neutral n{frame->vec[base], frame->vec[base + 1], {frame->vec[6], frame->vec[7]}};
        if (std::isfinite(n.brow) && std::isfinite(n.lid) && std::isfinite(n.gaze.x) && std::isfinite(n.gaze.y)) neutral.push_back(n);
    }
    const auto column = [&](auto&& of) {
        Doubles out;
        for (const Neutral& n : neutral) out.push_back(of(n));
        return out;
    };
    const auto lid_of = [](const Neutral& n) { return n.lid; };
    if (neutral.size() < kNeutralMinFrames) return std::nullopt;
    const double blink = kNeutralBlinkFraction * median(column(lid_of));
    std::erase_if(neutral, [&](const Neutral& n) { return !(n.lid >= blink); });
    if (neutral.size() < kNeutralMinFrames) return std::nullopt;

    const Doubles lids = column(lid_of);
    const double open_reading = median(lids);
    std::optional<double> closed_reading;
    if (const auto closed_rows = rows(kStepClosed); closed_rows.size() >= kMinFramesPerTarget) {
        Doubles values;
        for (const PassRecord* frame : closed_rows) values.push_back(frame->lid(eye));
        closed_reading = finite_median(std::move(values));
    }
    const std::optional<double> closed = closed_end(closed_reading, open_reading);
    if (!closed && closed_reading) {
        logger.warning(
            "NEXT expression refinement ({}): the closed capture read {:.2f} beside an open lid of {:.2f}, which is not a closed eye. "
            "Keeping the model's own closed end for this eye.",
            eye == EyeId::Left ? "l" : "r", *closed_reading, open_reading);
    }
    EyeExpressionRefinement result;
    std::vector<cv::Point2d> gaze;
    for (const Neutral& n : neutral) gaze.push_back(n.gaze);
    const Doubles x = column([](const Neutral& n) { return n.gaze.x; }), y = column([](const Neutral& n) { return n.gaze.y; });
    result.surface = LidSurface{fit_open_lid(lids, gaze), closed.value_or(0.0),
                                std::array{percentile(x, 2.0), percentile(x, 98.0), percentile(y, 2.0), percentile(y, 98.0)}};

    const double brow = median(column([](const Neutral& n) { return n.brow; }));
    if (brow >= kBrowNeutralMin && brow <= kBrowNeutralMax) result.brow_neutral = brow;

    const auto pupil = [&](const char* step) {
        Doubles values;
        for (const PassRecord* frame : rows(step)) {
            if (frame->pupil && frame->lid(eye) >= kPupilMinLid) values.push_back((*frame->pupil)[eye == EyeId::Left ? 0 : 1]);
        }
        return finite_median(std::move(values));
    };
    const auto bright = pupil(kStepPupilBright), dim = pupil(kStepPupilDim);
    if (bright && dim && *dim - *bright >= kPupilMinRange) result.pupil_range = {*bright, *dim};
    return result;
}

}  // namespace

SlotFit fit_gaze_slot(const cv::Mat& z, const cv::Mat& z_target, std::span<const int> groups, const cv::Mat& features,
                      const cv::Mat& taps) {
    const int n = z.rows;
    const size_t tap_size = taps.empty() ? 0 : taps.total() / static_cast<size_t>(n);
    const auto finite = [](const auto* values, size_t count) {
        return std::all_of(values, values + count, [](auto v) { return std::isfinite(v); });
    };
    Rows kept;
    for (int i = 0; i < n; ++i) {
        if (finite(z.ptr<double>(i), 2) && finite(z_target.ptr<double>(i), 2) && finite(features.ptr<double>(i), features.cols) &&
            finite(tap_size ? taps.ptr<float>(i) : nullptr, tap_size)) {
            kept.push_back(i);
        }
    }
    const int size = static_cast<int>(kept.size());

    SlotData data;
    cv::Mat used_taps = taps;
    data.features = features;
    if (size != n) {
        data.features.create(size, features.cols, CV_64F);
        for (int i = 0; i < size; ++i) std::copy_n(features.ptr<double>(kept[i]), features.cols, data.features.ptr<double>(i));
        if (tap_size) {
            std::vector<int> shape(taps.size.p, taps.size.p + taps.dims);
            shape[0] = size;
            used_taps = cv::Mat(shape, CV_32F);
            for (int i = 0; i < size; ++i) std::copy_n(taps.ptr<float>(kept[i]), tap_size, used_taps.ptr<float>(i));
        }
    }
    Rows dots;
    for (const int i : kept) {
        data.z.push_back({z.at<double>(i, 0), z.at<double>(i, 1)});
        data.target.push_back({z_target.at<double>(i, 0), z_target.at<double>(i, 1)});
        dots.push_back(groups[i]);
    }
    Rows unique = dots;
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    data.groups = static_cast<int>(unique.size());
    for (const int dot : dots) data.group.push_back(static_cast<int>(std::lower_bound(unique.begin(), unique.end(), dot) - unique.begin()));

    SlotFit fit;
    std::optional<L1Kernel> kernel;
    if (data.groups >= kMinTargets && features.cols > 0) kernel.emplace(data);
    fit.l1 = fit_residual(data, kernel, fit.report);
    if (!tap_size || data.groups < kMinTargets) return fit;
    SpatialAdapter l3 = fit_spatial(data, kernel ? &*kernel : nullptr, used_taps, fit.l1 ? fit.report.alpha : std::nullopt, fit.report);
    if (*fit.report.cv_l3 <= kL3KeepIfBelow * *fit.report.cv_base && *fit.report.cv_l3 <= kKeepIfBelow * fit.report.loto_none) {
        fit.report.kind = "l3";
        fit.l3 = std::move(l3);
    }
    return fit;
}

GazeFit fit_gaze_refinement(const std::map<int, std::vector<PassRecord>>& dot_frames, const std::map<int, cv::Point2d>& dot_targets,
                            std::span<const GazeSlot> slots, std::string_view model, std::optional<int> feat_dim,
                            std::optional<std::array<int, 3>> tap_shape) {
    // Dots in one place are held out together
    const auto place = [](cv::Point2d p) { return std::pair(std::nearbyint(p.x * 1e6), std::nearbyint(p.y * 1e6)); };
    std::map<std::pair<double, double>, int> places;
    for (const auto& [dot, target] : dot_targets) places.try_emplace(place(target), static_cast<int>(places.size()));

    GazeFit out;
    GazeRefinement refinement;
    refinement.model = model_key(model);
    refinement.feat_dim = feat_dim;
    refinement.tap_shape = tap_shape;
    for (const GazeSlot slot : slots) {
        std::vector<const PassRecord*> frames;
        Rows groups;
        std::vector<cv::Point2d> targets;
        for (const auto& [dot, recorded] : dot_frames) {
            const auto target = dot_targets.find(dot);
            if (target == dot_targets.end()) continue;
            const auto usable = usable_frames(recorded, slot);
            if (usable.size() < kMinFramesPerTarget) continue;
            frames.insert(frames.end(), usable.begin(), usable.end());
            groups.insert(groups.end(), usable.size(), places.at(place(target->second)));
            targets.insert(targets.end(), usable.size(), {pre_tanh(target->second.x), pre_tanh(target->second.y)});
        }
        if (frames.empty()) {
            out.reports[slot].loto_none = kInf;
            continue;
        }
        const int n = static_cast<int>(frames.size());
        const auto eyes = slot_eyes(slot);
        const int eye_count = static_cast<int>(eyes.size());
        const int dim = frames.front()->feat.cols;
        const bool with_taps =
            tap_shape && std::all_of(frames.begin(), frames.end(), [&](const PassRecord* f) { return same_shape(f->tap, *tap_shape); });
        cv::Mat z(n, 2, CV_64F), z_target(n, 2, CV_64F), features(n, eye_count * dim, CV_64F), taps;
        if (with_taps) taps.create(std::vector<int>{n, eye_count, (*tap_shape)[0], (*tap_shape)[1], (*tap_shape)[2]}, CV_32F);
        for (int i = 0; i < n; ++i) {
            const PassRecord& frame = *frames[i];
            for (int c = 0; c < 2; ++c) z.at<double>(i, c) = pre_tanh(frame.vec[slot_column(slot) + c]);
            z_target.at<double>(i, 0) = targets[i].x;
            z_target.at<double>(i, 1) = targets[i].y;
            for (int e = 0; e < eye_count; ++e) {
                const float* from = frame.feat.ptr<float>(eyes[e]);
                std::copy_n(from, dim, features.ptr<double>(i) + e * dim);
                if (!with_taps) continue;
                const int size = static_cast<int>(frame.tap.total() / 2);
                const cv::Mat half(1, size, CV_16F, const_cast<uchar*>(frame.tap.ptr(eyes[e])));
                cv::Mat whole(1, size, CV_32F, taps.ptr<float>(i, e));
                half.convertTo(whole, CV_32F);
            }
        }
        SlotFit fit = fit_gaze_slot(z, z_target, groups, features, taps);
        out.reports[slot] = fit.report;
        refinement.slots[static_cast<int>(slot)] = std::move(fit.l1);
        refinement.spatial[static_cast<int>(slot)] = std::move(fit.l3);
    }
    const bool any = std::any_of(refinement.slots.begin(), refinement.slots.end(), [](const auto& l1) { return l1.has_value(); });
    if (any || refinement.has_spatial()) out.refinement = GazeRefinement::from_payload(refinement.to_payload());
    return out;
}

std::optional<cv::Point2d> invert_mapping(const std::function<cv::Point2d(cv::Point2d)>& to_tangents, cv::Point2d target, cv::Point2d start,
                                          int iterations, double tolerance) {
    constexpr double kReach = 0.98, kProbe = 1e-4, kMaxStep = 0.25;
    const auto held = [](cv::Point2d p) { return cv::Point2d(clip(p.x, -kReach, kReach), clip(p.y, -kReach, kReach)); };
    cv::Point2d p = held(start);
    for (int i = 0; i < iterations; ++i) {
        const cv::Point2d at = to_tangents(p);
        const cv::Point2d r = at - target;
        if (!std::isfinite(r.x) || !std::isfinite(r.y)) return std::nullopt;
        if (std::max(std::abs(r.x), std::abs(r.y)) < tolerance) return p;
        const cv::Point2d dx = (to_tangents({p.x + kProbe, p.y}) - at) / kProbe, dy = (to_tangents({p.x, p.y + kProbe}) - at) / kProbe;
        double slopes[] = {dx.x + 1e-9, dy.x, dx.y, dy.y + 1e-9};
        double step[] = {r.x, r.y};
        if (!solve(slopes, step, 2, 1)) return std::nullopt;
        p = held({p.x - clip(step[0], -kMaxStep, kMaxStep), p.y - clip(step[1], -kMaxStep, kMaxStep)});
    }
    const cv::Point2d r = to_tangents(p) - target;
    if (std::abs(r.x) < 1e-3 && std::abs(r.y) < 1e-3) return p;
    return std::nullopt;
}

std::array<double, 6> fit_open_lid(std::span<const double> lids, std::span<const cv::Point2d> gaze, double ridge) {
    double a[36] = {};
    std::array<double, 6> b{};
    for (size_t n = 0; n < lids.size(); ++n) {
        const auto [x, y] = std::pair(gaze[n].x, gaze[n].y);
        const double basis[] = {1.0, x, std::max(y, 0.0), std::min(y, 0.0), x * x, y * y};
        for (int i = 0; i < 6; ++i) {
            for (int j = 0; j < 6; ++j) a[i * 6 + j] += basis[i] * basis[j];
            b[i] += basis[i] * lids[n];
        }
    }
    const double penalty = ridge * static_cast<double>(std::max<size_t>(lids.size(), 1));
    for (int i = 0; i < 6; ++i) a[i * 7] += (i ? penalty : 0.0) + 1e-9;
    solve(a, b.data(), 6, 1);
    return b;
}

std::optional<double> closed_end(std::optional<double> closed_reading, double open_reading) {
    if (!closed_reading || *closed_reading > std::min(kClosedMax, open_reading - kClosedMinGap)) return std::nullopt;
    return std::max(0.0, *closed_reading) + kClosedMargin;
}

std::optional<ExpressionRefinement> fit_expression_refinement(const StepFrames& steps, const std::optional<std::string>& model,
                                                              std::optional<int> feat_dim) {
    ExpressionRefinement out{model, feat_dim, fit_expression_eye(steps, EyeId::Left), fit_expression_eye(steps, EyeId::Right)};
    if (!out.left && !out.right) return std::nullopt;
    return out;
}

}  // namespace etvr::refinement
