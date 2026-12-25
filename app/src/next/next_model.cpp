#include "next/next_model.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <filesystem>
#include <stdexcept>

#include <fmt/format.h>

#include "core/clock.hpp"
#include "core/paths.hpp"
#include "next/next_input.hpp"
#include "trackers/one_euro_filter.hpp"

namespace etvr {
namespace {

constexpr size_t kBrowMedianWindow = 5;
constexpr size_t kGazeMedianWindow = 3;
constexpr size_t kPupilMedianWindow = 9;
constexpr double kPupilMinCutoff = 1.0;
constexpr double kPupilBeta = 2.0;
constexpr std::array<float, 5> kFilterMul = {1.0f, 10.0f, 5.0f, 0.1f, 0.1f};  // brow, lid, squeeze, gaze x, y

struct HmdModels {
    std::string_view hmd;
    std::string_view date;
    GazeRangeDeg range;
};
// By kHmdTypes
constexpr std::array<HmdModels, 3> kModels = {{
    {"ETVR", "122126", {36.0, 20.0, 40.0}},
    {"BSB", "121926", {30.5, 20.0, 40.0}},
    {"PSVR", "122026", {35.6, 20.0, 40.0}},
}};

const HmdModels& models_for(std::string_view hmd) {
    return *std::find_if(kModels.begin(), kModels.end() - 1, [&](const HmdModels& models) { return models.hmd == hmd; });
}

std::string upper(std::string_view text) {
    std::string result(text);
    for (char& c : result) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return result;
}

template <size_t N>
bool contains(const std::array<std::string_view, N>& names, std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

}  // namespace

// ---- Choosing the model ----

ModelVariant split_variant(std::string_view variant) {
    constexpr const char* kSpace = " \t\n\v\f\r";
    const std::string text = upper(variant);
    std::array<std::string, 2> parts;
    size_t at = 0;
    for (std::string& part : parts) {
        at = text.find_first_not_of(kSpace, at);
        if (at == std::string::npos) break;
        const size_t end = std::min(text.find_first_of(kSpace, at), text.size());
        part = text.substr(at, end - at);
        at = end;
    }
    auto& [hmd, size] = parts;
    if (hmd == "TOBII" || hmd == "PSVR/TOBII") hmd = "PSVR";
    if (!contains(kHmdTypes, hmd)) hmd = kHmdTypes[0];
    if (!contains(kModelSizes, size)) size = kDefaultModelSize;
    return {hmd, size};
}

std::string compose_variant(std::string_view hmd, std::string_view size) {
    const ModelVariant variant = split_variant(fmt::format("{} {}", hmd, size));
    return variant.size == kDefaultModelSize ? variant.hmd : fmt::format("{} {}", variant.hmd, variant.size);
}

std::string variant_from_settings(const Settings& settings) {
    const ModelVariant variant = split_variant(settings.gui_model_variant);
    return compose_variant(variant.hmd, settings.gui_model_size.empty() ? variant.size : settings.gui_model_size);
}

GazeRangeDeg model_gaze_range_deg(const Settings& settings) { return models_for(split_variant(settings.gui_model_variant).hmd).range; }

std::string model_file_for_variant(std::string_view variant, const ModelExists& exists) {
    const auto [hmd, size] = split_variant(variant);
    const std::string name = fmt::format("{}_{}", hmd, models_for(hmd).date);
    std::vector<std::string> candidates;
    if (size == "LITE") candidates.push_back(fmt::format("assets/models/NEXT_{}.fp16.onnx", name));
    if (size == "XL") candidates.push_back(fmt::format("assets/models/NEXT_XL_{}.onnx", name));
    if (size == "XL" || size == "LARGE") candidates.push_back(fmt::format("assets/models/NEXT_LARGE_{}.onnx", name));
    for (std::string& candidate : candidates) {
        std::error_code error;
        if (exists ? exists(candidate) : std::filesystem::exists(paths::resource(candidate), error)) return std::move(candidate);
    }
    return fmt::format("assets/models/NEXT_{}.onnx", name);
}

std::optional<std::string> calibration_model_name(std::string_view model_path) {
    if (model_path.empty()) return std::nullopt;
    std::string name(model_path.substr(model_path.find_last_of("/\\") + 1));  // npos + 1 is 0
    constexpr std::string_view kLite = ".fp16";
    for (size_t at; (at = name.find(kLite)) != std::string::npos;) name.erase(at, kLite.size());
    return name;
}

// ---- Output filters ----

TimedMedian::TimedMedian(size_t samples, double step_s, size_t min_samples)
    : samples_(samples), span_s_((static_cast<double>(samples) - 0.5) * step_s), min_samples_(std::min(min_samples, samples)) {
    items_.reserve(samples + 1);
    sorted_.reserve(samples + 1);
}

double TimedMedian::operator()(double value, double now) {
    items_.emplace_back(now, value);
    size_t old = items_.size() > samples_ ? 1 : 0;
    while (items_.size() - old > min_samples_ && now - items_[old].first > span_s_) ++old;
    items_.erase(items_.begin(), items_.begin() + static_cast<std::ptrdiff_t>(old));

    // An insertion sort: there are at most a few values, and a NaN does no harm
    sorted_.clear();
    for (const auto& [time, v] : items_) {
        size_t at = sorted_.size();
        while (at > 0 && v < sorted_[at - 1]) --at;
        sorted_.insert(sorted_.begin() + static_cast<std::ptrdiff_t>(at), v);
    }
    const size_t middle = sorted_.size() / 2;
    return sorted_.size() % 2 == 1 ? sorted_[middle] : (sorted_[middle - 1] + sorted_[middle]) / 2.0;
}

PupilFilter::PupilFilter() : median_(kPupilMedianWindow) {}
PupilFilter::~PupilFilter() = default;
PupilFilter::PupilFilter(PupilFilter&&) noexcept = default;
PupilFilter& PupilFilter::operator=(PupilFilter&&) noexcept = default;

std::optional<double> PupilFilter::operator()(std::optional<double> raw, bool usable, double now) {
    if (!raw || !usable || !std::isfinite(*raw)) return value_;
    const double x = median_(std::clamp(*raw, 0.0, 1.0), now);
    std::array<double, 1> values{static_cast<float>(x)};
    if (!filter_) {
        filter_ = std::make_unique<OneEuroFilter>(std::vector<double>(values.begin(), values.end()),
                                                  OneEuroOptions{kPupilMinCutoff, kPupilBeta, 1.0, kNextFilterStepS}, now);
        value_ = x;
    } else {
        filter_->filter(values, now);
        value_ = std::clamp(values[0], 0.0, 1.0);
    }
    return value_;
}

// ---- Running it for one eye ----

struct NextRunner::Impl {
    Impl(std::string variant_name, bool gpu, EyeId eye_id, NextSession next_session, std::function<double()> now)
        : variant(std::move(variant_name)),
          use_gpu(gpu),
          left(eye_id == EyeId::Left),
          session(std::move(next_session)),
          clock(std::move(now)),
          input(session.info()),
          filter(std::vector<double>(5, 0.0), OneEuroOptions{1.0, 0.0, 1.0, kNextFilterStepS}, clock()) {
        const NextModelInfo& info = session.info();
        if (info.input_channels != (info.hybrid ? 6 : 3) * info.temporal_frames || (!info.hybrid && info.output_size != 5)) {
            throw std::runtime_error(info.path + " cannot track one eye");
        }
    }

    const std::string variant;
    const bool use_gpu;
    const bool left;
    NextSession session;
    const std::function<double()> clock;
    NextInput input;
    std::deque<cv::Mat> history;  // earlier pictures of a model that takes several, the newest last
    OneEuroFilter filter;
    TimedMedian brow{kBrowMedianWindow}, gaze_x{kGazeMedianWindow}, gaze_y{kGazeMedianWindow};
    PupilFilter pupil_filter;
    std::optional<cv::Point2d> raw_gaze;
    std::optional<double> pupil;
};

NextRunner::NextRunner(std::string variant, bool use_gpu, EyeId eye)
    : NextRunner(variant, use_gpu, eye, load_next_session(model_file_for_variant(variant), use_gpu, "NEXT " + variant), now_s) {}

NextRunner::NextRunner(std::string variant, bool use_gpu, EyeId eye, NextSession session, std::function<double()> clock)
    : impl_(std::make_unique<Impl>(std::move(variant), use_gpu, eye, std::move(session), std::move(clock))) {}

NextRunner::~NextRunner() = default;

NextEyeOutput NextRunner::run(const cv::Mat& bgr, double base_cutoff, double base_beta) {
    Impl& s = *impl_;
    const NextModelInfo& info = s.session.info();
    // As in Python, in float32
    for (size_t i = 0; i < kFilterMul.size(); ++i) {
        s.filter.min_cutoff()[i] = static_cast<float>(base_cutoff) * kFilterMul[i];
        s.filter.beta()[i] = static_cast<float>(base_beta) * kFilterMul[i];
    }

    const auto frames = static_cast<size_t>(info.temporal_frames), stride = static_cast<size_t>(info.frame_stride);
    s.history.push_back(s.input.resize(bgr));
    if (s.history.size() > (frames - 1) * stride + 1) s.history.pop_front();
    const size_t newest = s.history.size() - 1;
    for (size_t k = 0; k < frames; ++k) {
        const size_t age = (frames - 1 - k) * stride;
        const size_t slot = info.hybrid ? 2 * k + (s.left ? 0 : 1) : k;  // the other eye's slot stays black
        s.input.set(slot, s.history[age < newest ? newest - age : 0]);
    }

    const NextOutputs outputs = s.session.run(s.input.tensor());
    const double now = s.clock();
    std::array<float, 5> raw;
    if (info.hybrid) {
        const auto own = outputs.values.begin() + (s.left ? 0 : 3);
        std::copy(own, own + 3, raw.begin());
        raw[3] = outputs.values[6];
        raw[4] = outputs.values[7] * static_cast<float>(kSharedGazeYSign);
        if (outputs.pupil) s.pupil = s.pupil_filter((*outputs.pupil)[s.left ? 0 : 1], raw[1] >= kPupilLidHold, now);
    } else {
        std::copy_n(outputs.values.begin(), raw.size(), raw.begin());
    }
    s.raw_gaze = cv::Point2d(raw[3], raw[4]);

    raw[0] = static_cast<float>(s.brow(raw[0], now));
    raw[3] = static_cast<float>(s.gaze_x(raw[3], now));
    raw[4] = static_cast<float>(s.gaze_y(raw[4], now));
    std::array<double, 5> out;
    std::copy(raw.begin(), raw.end(), out.begin());
    s.filter.filter(out, now);
    return {out[3], out[4], out[0], out[1], out[2]};
}

void NextRunner::reset_history() { impl_->history.clear(); }

const std::string& NextRunner::variant() const { return impl_->variant; }
bool NextRunner::use_gpu() const { return impl_->use_gpu; }
const std::string& NextRunner::model_path() const { return impl_->session.info().path; }
const std::string& NextRunner::gaze_space() const { return impl_->session.info().gaze_space; }
std::optional<cv::Point2d> NextRunner::raw_gaze() const { return impl_->raw_gaze; }
std::optional<double> NextRunner::pupil() const { return impl_->pupil; }

}  // namespace etvr
