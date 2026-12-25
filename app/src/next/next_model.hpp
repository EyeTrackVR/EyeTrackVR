// Which NEXT model the settings pick, its small output filters, and the runner of one eye by itself, used where the
// shared model (next_stereo_model.hpp) is missing (next_model.py)
#pragma once
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "next/next_session.hpp"

namespace etvr {

class OneEuroFilter;

// ---- Choosing the model ----

inline constexpr std::array<std::string_view, 3> kHmdTypes = {"ETVR", "BSB", "PSVR"};
inline constexpr std::array<std::string_view, 4> kModelSizes = {"LITE", "NORMAL", "LARGE", "XL"};  // lightest to best
inline constexpr std::string_view kDefaultModelSize = "NORMAL";

struct ModelVariant {
    std::string hmd;   // one of kHmdTypes
    std::string size;  // one of kModelSizes
    bool operator==(const ModelVariant&) const = default;
};
// Variants are written "BSB" or "BSB LARGE". Unknown parts become ETVR and NORMAL; TOBII is PSVR
ModelVariant split_variant(std::string_view variant);
std::string compose_variant(std::string_view hmd, std::string_view size = kDefaultModelSize);
std::string variant_from_settings(const Settings& settings);

// Eye rotation in degrees that the chosen headset's models call 1. Not the output limits in Settings
struct GazeRangeDeg {
    double yaw = 0.0;
    double up = 0.0;
    double down = 0.0;
};
GazeRangeDeg model_gaze_range_deg(const Settings& settings);

// exists gets the path relative to the resource folder. Empty: looks for the bundled file
using ModelExists = std::function<bool(const std::string& relative)>;
// "assets/models/NEXT_ETVR_122126.onnx". The next smaller file when the size has none; the name even when that is missing
std::string model_file_for_variant(std::string_view variant, const ModelExists& exists = {});
// The name Smart Calib stores with a calibration: no folder (/ or \), the same for a LITE model as for the full one.
// nullopt for ""
std::optional<std::string> calibration_model_name(std::string_view model_path);

// ---- Output filters. Not thread-safe; now is now_s() ----

inline constexpr double kNextFilterStepS = 1.0 / 120.0;
inline constexpr double kSharedGazeYSign = -1.0;  // turns the y of the models of both eyes into y up
inline constexpr double kPupilLidHold = 0.25;     // with the lid below this the pupil reading is held

// The median over the last `samples` steps of time, and over at least min_samples values
class TimedMedian {
public:
    explicit TimedMedian(size_t samples, double step_s = kNextFilterStepS, size_t min_samples = 3);
    double operator()(double value, double now);

private:
    size_t samples_;
    double span_s_;
    size_t min_samples_;
    std::vector<std::pair<double, double>> items_;  // time, value; the oldest first
    std::vector<double> sorted_;                    // scratch
};

class PupilFilter {
public:
    PupilFilter();
    ~PupilFilter();
    PupilFilter(PupilFilter&&) noexcept;
    PupilFilter& operator=(PupilFilter&&) noexcept;

    // The filtered reading, 0..1; the last one when raw is not usable; nullopt before the first
    std::optional<double> operator()(std::optional<double> raw, bool usable, double now);

private:
    TimedMedian median_;
    std::unique_ptr<OneEuroFilter> filter_;
    std::optional<double> value_;
};

// ---- Running it for one eye ----

// The filtered outputs for one eye. Gaze in the model's space with y up, before any calibration; the rest 0..1
struct NextEyeOutput {
    double gaze_x = 0.0;
    double gaze_y = 0.0;
    double eyebrow = 0.0;
    double eyelid = 0.0;
    double squeeze = 0.0;
};

// Owned by one eye's processing thread, which makes every call
class NextRunner {
public:
    // Loads the model: slow, throws when it cannot be loaded
    explicit NextRunner(std::string variant, bool use_gpu = false, EyeId eye = EyeId::Left);
    // Tests: with their own session and clock
    NextRunner(std::string variant, bool use_gpu, EyeId eye, NextSession session, std::function<double()> clock);
    ~NextRunner();
    NextRunner(const NextRunner&) = delete;
    NextRunner& operator=(const NextRunner&) = delete;

    // bgr: CV_8UC3 of any size, not kept. The two filter values come from Settings. Blocks for the inference; throws
    // when it fails
    NextEyeOutput run(const cv::Mat& bgr, double base_cutoff = 0.0004, double base_beta = 0.9);
    // Forgets earlier frames, for a picture that was turned or cropped anew
    void reset_history();

    const std::string& variant() const;
    bool use_gpu() const;
    const std::string& model_path() const;
    const std::string& gaze_space() const;  // "norm" or "tan"
    // Of the last run
    std::optional<cv::Point2d> raw_gaze() const;  // before the filters; nullopt before the first run
    std::optional<double> pupil() const;          // filtered; nullopt when the model has none

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
