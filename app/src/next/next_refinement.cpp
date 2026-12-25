#include "next/next_refinement.hpp"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "core/log.hpp"
#include "next/refinement_math.hpp"
#include "platform/sha256.hpp"

namespace etvr::refinement {

namespace {

const double kMaxZ = std::atanh(kZClip);
constexpr double kLidSurfaceEps = 0.03;
constexpr double kPupilMinRange = 0.05;
constexpr double kPupilMinLid = 0.25;
constexpr int kFormat = 2;  // of the expression JSON

cv::Vec2d hold(cv::Vec2d v, const Range& range) { return {clip(v[0], range(0, 0), range(1, 0)), clip(v[1], range(0, 1), range(1, 1))}; }

float hardswish(float a) { return a * std::clamp(a + 3.0f, 0.0f, 6.0f) / 6.0f; }
double hardswish(double a) { return a * std::clamp(a + 3.0, 0.0, 6.0) / 6.0; }

// features: one or two parts, one after the other
template <class T>
std::optional<cv::Vec2d> residual_delta(const ResidualAdapter& a, cv::Vec2d z, std::span<const T> first, std::span<const T> second = {}) {
    if (first.size() + second.size() != static_cast<size_t>(a.U.rows)) return std::nullopt;
    const double* mu = a.mu.ptr<double>();
    const double* sd = a.sd.ptr<double>();
    const double* u = a.U.ptr<double>();
    cv::Vec2d out(0.0, 0.0);
    for (const std::span<const T> part : {first, second}) {
        for (const T value : part) {
            const double f = (static_cast<double>(value) - *mu++) / *sd++;
            out[0] += f * u[0];
            out[1] += f * u[1];
            u += 2;
        }
    }
    if (a.f_range) out = hold(out, *a.f_range);
    out += a.b;
    if (a.A) {
        const cv::Vec2d x = a.x_range ? hold(z, *a.x_range) : z;
        out[0] += x[0] * (*a.A)(0, 0) + x[1] * (*a.A)(1, 0);
        out[1] += x[0] * (*a.A)(0, 1) + x[1] * (*a.A)(1, 1);
    }
    for (int i = 0; i < 2; ++i) out[i] = std::isfinite(out[i]) ? clip(out[i], -a.max_delta, a.max_delta) : 0.0;
    return out;
}

// tap: eyes x channels x height x width
std::optional<cv::Vec2d> spatial_delta(const SpatialAdapter& a, const float* tap, int eyes, int channels, int height, int width,
                                       cv::Vec2d z) {
    const int hidden_width = a.W1.cols;
    const int grid_h = std::min(a.grid, height);
    const int grid_w = std::min(a.grid, width);
    const int cells = grid_h * grid_w;
    if (channels != a.mu.cols || cells < 1 || eyes * cells * hidden_width + 2 != a.W2.rows) return std::nullopt;
    const int size = height * width;
    const float* mu = a.mu.ptr<float>();
    const float* sd = a.sd.ptr<float>();

    cv::AutoBuffer<float, 1024> map(static_cast<size_t>(size) * hidden_width);
    cv::AutoBuffer<float, 256> row(size);
    cv::AutoBuffer<double, 256> hidden(a.W2.cols);
    for (int j = 0; j < a.W2.cols; ++j) hidden[j] = a.b2.ptr<float>()[j];
    int input = 0;
    const auto feed = [&](double value) {
        const float* w = a.W2.ptr<float>(input++);
        for (int j = 0; j < a.W2.cols; ++j) hidden[j] += value * w[j];
    };
    for (int eye = 0; eye < eyes; ++eye) {
        for (int r = 0; r < hidden_width; ++r) std::fill_n(map.data() + r * size, size, a.c.ptr<float>()[r]);
        for (int ch = 0; ch < channels; ++ch, tap += size) {
            const float* w = a.W1.ptr<float>(ch);
            for (int s = 0; s < size; ++s) row[s] = (tap[s] - mu[ch]) / sd[ch];
            for (int r = 0; r < hidden_width; ++r) {
                float* out = map.data() + r * size;
                for (int s = 0; s < size; ++s) out[s] += row[s] * w[r];
            }
        }
        for (float& v : std::span(map.data(), static_cast<size_t>(size) * hidden_width)) v = hardswish(v);
        // The mean over each cell of the grid
        for (int i = 0; i < grid_h; ++i) {
            const int y0 = i * height / grid_h, y1 = ((i + 1) * height + grid_h - 1) / grid_h;
            for (int j = 0; j < grid_w; ++j) {
                const int x0 = j * width / grid_w, x1 = ((j + 1) * width + grid_w - 1) / grid_w;
                for (int r = 0; r < hidden_width; ++r) {
                    double sum = 0.0;
                    for (int y = y0; y < y1; ++y) {
                        for (int x = x0; x < x1; ++x) sum += map[r * size + y * width + x];
                    }
                    feed(sum / ((y1 - y0) * (x1 - x0)));
                }
            }
        }
    }
    feed(static_cast<float>(z[0]));
    feed(static_cast<float>(z[1]));
    cv::Vec2d out(a.b3.ptr<float>()[0], a.b3.ptr<float>()[1]);
    for (int j = 0; j < a.W2.cols; ++j) {
        const double h = hardswish(hidden[j]);
        out[0] += h * a.W3.ptr<float>(j)[0];
        out[1] += h * a.W3.ptr<float>(j)[1];
    }
    for (int i = 0; i < 2; ++i) {
        if (!std::isfinite(out[i])) out[i] = 0.0;
    }
    return a.d_range ? hold(out, *a.d_range) : out;
}

bool usable_features(const cv::Mat& feat) { return feat.dims == 2 && feat.rows == 2 && feat.type() == CV_32F; }
bool usable_tap(const cv::Mat& tap) { return tap.dims == 4 && tap.size[0] == 2 && tap.type() == CV_32F && tap.isContinuous(); }

// vec: 8 or 12 outputs with y up. feat and tap: usable, or a null tap
void correct_gaze(const GazeRefinement& state, std::span<double> vec, const cv::Mat& feat, EyesValid valid, const cv::Mat* tap) {
    const std::span<const float> left(feat.ptr<float>(0), static_cast<size_t>(feat.cols));
    const std::span<const float> right(feat.ptr<float>(1), static_cast<size_t>(feat.cols));
    const auto correct = [&](int column, GazeSlot slot) {
        const auto& l1 = state.slots[static_cast<int>(slot)];
        const auto& l3 = state.spatial[static_cast<int>(slot)];
        if (!l1 && !l3) return;
        const cv::Vec2d z(pre_tanh(vec[column]), pre_tanh(vec[column + 1]));
        cv::Vec2d refined = z;
        if (l1) {
            const auto step = slot == GazeSlot::Fused ? residual_delta(*l1, z, left, right)
                                                      : residual_delta(*l1, z, slot == GazeSlot::MonoL ? left : right);
            if (step) refined += *step;
        }
        if (l3 && tap) {
            const int channels = tap->size[1], height = tap->size[2], width = tap->size[3];
            const float* data = tap->ptr<float>() + (slot == GazeSlot::MonoR ? channels * height * width : 0);
            if (const auto step = spatial_delta(*l3, data, slot == GazeSlot::Fused ? 2 : 1, channels, height, width, refined))
                refined += *step;
        }
        for (int i = 0; i < 2; ++i) {
            vec[column + i] = std::tanh(clip(z[i] + clip(refined[i] - z[i], -kMaxGazeDz, kMaxGazeDz), -kMaxZ, kMaxZ));
        }
    };
    if (valid.left || valid.right) correct(6, valid.left && valid.right ? GazeSlot::Fused : valid.left ? GazeSlot::MonoL : GazeSlot::MonoR);
    if (vec.size() < 12) return;
    if (valid.left) correct(8, GazeSlot::MonoL);
    if (valid.right) correct(10, GazeSlot::MonoR);
}

// -- The binary form: a header, then per slot its arrays, then a CRC-32. Little endian --

constexpr std::string_view kMagic = "NXR";
constexpr int kPayloadVersion = 3;  // 2 had no ranges
constexpr size_t kKeyBytes = 8;
constexpr int kHalfMinSize = 256;  // larger tables are stored as float16

[[noreturn]] void damaged() { throw std::runtime_error("damaged gaze refinement"); }

constexpr std::string_view kBase64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(std::string_view data) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
        const size_t n = std::min<size_t>(3, data.size() - i);
        uint32_t bits = 0;
        for (size_t k = 0; k < 3; ++k) bits = bits << 8 | (k < n ? static_cast<uint8_t>(data[i + k]) : 0u);
        for (size_t k = 0; k < 4; ++k) out += k <= n ? kBase64[bits >> (18 - 6 * k) & 63] : '=';
    }
    return out;
}

std::string base64_decode(std::string_view text) {
    if (text.size() % 4) damaged();
    size_t padding = 0;
    while (padding < 2 && padding < text.size() && text[text.size() - 1 - padding] == '=') ++padding;
    std::string out;
    out.reserve(text.size() / 4 * 3);
    uint32_t bits = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        size_t value = 0;
        if (i < text.size() - padding) {
            value = kBase64.find(text[i]);
            if (value == std::string_view::npos) damaged();
        }
        bits = bits << 6 | static_cast<uint32_t>(value);
        if (i % 4 == 3) {
            for (int shift = 16; shift >= 0; shift -= 8) out += static_cast<char>(bits >> shift & 255);
        }
    }
    out.erase(out.size() - padding);
    return out;
}

uint32_t crc_of(std::string_view data) {
    return static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(data.data()), data.size()));
}

class Writer {
public:
    std::string bytes;

    template <class T>
    void put(T value) {
        for (size_t i = 0; i < sizeof(T); ++i) bytes += static_cast<char>(static_cast<uint64_t>(value) >> (8 * i) & 255);
    }
    // dims: 1 stores a row as a list
    void array(const cv::Mat& values, int dims) {
        cv::Mat a;  // older OpenCVs lose the shape of an empty one here
        values.convertTo(a, CV_32F);
        const int size = static_cast<int>(a.total());
        const float* data = a.ptr<float>();
        const bool half = dims == 2 && size >= kHalfMinSize && std::all_of(data, data + size, [](float v) { return std::abs(v) < 6e4f; });
        put<uint8_t>(half);
        put<uint8_t>(static_cast<uint8_t>(dims));
        if (dims == 2) put<uint16_t>(static_cast<uint16_t>(values.rows));
        put<uint16_t>(static_cast<uint16_t>(values.cols));
        if (half) {
            cv::Mat small;
            a.convertTo(small, CV_16F);
            for (int i = 0; i < size; ++i) put(small.ptr<uint16_t>()[i]);
        } else {
            for (int i = 0; i < size; ++i) {
                uint32_t bits;
                std::memcpy(&bits, data + i, sizeof bits);
                put(bits);
            }
        }
    }
    void range(const std::optional<Range>& r) { array(r ? cv::Mat(*r) : cv::Mat(0, 2, CV_64F), 2); }
};

class Reader {
public:
    explicit Reader(std::string_view bytes) : bytes_(bytes) {}

    std::string_view take(size_t count) {
        if (count > bytes_.size()) damaged();
        const std::string_view out = bytes_.substr(0, count);
        bytes_.remove_prefix(count);
        return out;
    }
    template <class T>
    T get() {
        uint64_t value = 0;
        int shift = 0;
        for (const char c : take(sizeof(T))) value |= static_cast<uint64_t>(static_cast<uint8_t>(c)) << shift, shift += 8;
        return static_cast<T>(value);
    }
    // CV_32F, rows x cols; -1: any size
    cv::Mat array(int dims, int rows, int cols) {
        const int half = get<uint8_t>();
        if (half > 1 || get<uint8_t>() != dims) damaged();
        const int got_rows = dims == 2 ? get<uint16_t>() : 1;
        const int got_cols = get<uint16_t>();
        if ((rows >= 0 && got_rows != rows) || (cols >= 0 && got_cols != cols)) damaged();
        const size_t size = static_cast<size_t>(got_rows) * static_cast<size_t>(got_cols);
        if (size * (half ? 2 : 4) > bytes_.size()) damaged();
        cv::Mat a(got_rows, got_cols, half ? CV_16F : CV_32F);
        for (size_t i = 0; i < size; ++i) {
            if (half) {
                a.ptr<uint16_t>()[i] = get<uint16_t>();
            } else {
                const auto bits = get<uint32_t>();
                std::memcpy(a.ptr<float>() + i, &bits, sizeof bits);
            }
        }
        if (half) a.convertTo(a, CV_32F);
        if (!std::all_of(a.ptr<float>(), a.ptr<float>() + size, [](float v) { return std::isfinite(v); })) damaged();
        return a;
    }
    std::optional<Range> range() {
        const cv::Mat a = array(2, -1, 2);
        if (a.empty()) return std::nullopt;
        if (a.rows != 2) damaged();
        const Range out(a.at<float>(0, 0), a.at<float>(0, 1), a.at<float>(1, 0), a.at<float>(1, 1));
        if (!(out(0, 0) <= out(1, 0) && out(0, 1) <= out(1, 1))) damaged();
        return out;
    }
    bool done() const { return bytes_.empty(); }

private:
    std::string_view bytes_;
};

cv::Mat to_double(const cv::Mat& a) {
    cv::Mat out;
    a.convertTo(out, CV_64F);
    return out;
}

// Moves neutral to target and keeps both ends
double anchor_neutral(double value, std::optional<double> neutral, double target) {
    if (!neutral || !(*neutral > 0.0 && *neutral < 1.0)) return value;
    const double n = *neutral;
    const double v = value > 0.0 ? std::min(1.0, value) : 0.0;
    if (v <= n) return target * (v / n);
    return target + (1.0 - target) * ((v - n) / (1.0 - n));
}

double without_nan(double v) {
    if (std::isnan(v)) return 0.0;
    return clip(v, std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max());
}

Json eye_to_json(const EyeExpressionRefinement& eye) {
    Json out = Json::object();
    if (eye.surface) {
        out["surface"] = {{"o", eye.surface->o}, {"closed", eye.surface->closed}};
        if (eye.surface->box) out["surface"]["box"] = *eye.surface->box;
    }
    if (eye.brow_neutral) out["brow_neutral"] = *eye.brow_neutral;
    if (eye.pupil_range) out["pupil_range"] = *eye.pupil_range;
    return out;
}

// The value of a key, nullptr when it is missing, null or empty
const Json* field(const Json& json, const char* key) {
    const auto it = json.find(key);
    return it == json.end() || it->empty() ? nullptr : &*it;
}

template <size_t N>
std::array<double, N> numbers(const Json& json) {
    if (!json.is_array() || json.size() != N) throw std::runtime_error("bad expression refinement");
    return json.get<std::array<double, N>>();
}

EyeExpressionRefinement eye_from_json(const Json& json) {
    EyeExpressionRefinement out;
    if (const Json* surface = field(json, "surface")) {
        out.surface = LidSurface{numbers<6>(surface->at("o")), surface->at("closed").get<double>(), std::nullopt};
        if (const Json* box = field(*surface, "box")) out.surface->box = numbers<4>(*box);
    }
    if (const Json* brow = field(json, "brow_neutral")) out.brow_neutral = brow->get<double>();
    if (const Json* pupil = field(json, "pupil_range")) out.pupil_range = numbers<2>(*pupil);
    return out;
}

}  // namespace

// ---- The gaze refinement ----

std::string_view slot_name(GazeSlot slot) {
    static constexpr std::string_view kNames[] = {"fused", "mono_l", "mono_r"};
    return kNames[static_cast<int>(slot)];
}

std::optional<cv::Vec2d> ResidualAdapter::delta(cv::Vec2d z, std::span<const double> features) const {
    return residual_delta(*this, z, features);
}

std::optional<cv::Vec2d> SpatialAdapter::delta(const cv::Mat& tap, cv::Vec2d z) const {
    if (tap.dims != 4 || tap.type() != CV_32F || !tap.isContinuous()) return std::nullopt;
    return spatial_delta(*this, tap.ptr<float>(), tap.size[0], tap.size[1], tap.size[2], tap.size[3], z);
}

std::vector<double> GazeRefinement::apply(std::vector<double> vec, const cv::Mat& feat, EyesValid valid, const cv::Mat& tap) const {
    if (vec.size() >= 8 && usable_features(feat)) correct_gaze(*this, vec, feat, valid, usable_tap(tap) ? &tap : nullptr);
    return vec;
}

std::string GazeRefinement::to_payload() const {
    Writer out;
    out.bytes = kMagic;
    out.put<uint8_t>(kPayloadVersion);
    for (size_t i = 0; i < kKeyBytes; ++i) {
        out.put(static_cast<uint8_t>(model.size() == 2 * kKeyBytes ? std::stoi(model.substr(2 * i, 2), nullptr, 16) : 0));
    }
    out.put(static_cast<uint16_t>(feat_dim.value_or(0)));
    for (const int size : tap_shape.value_or(std::array{0, 0, 0})) out.put(static_cast<uint16_t>(size));
    uint8_t count = 0;
    for (size_t i = 0; i < slots.size(); ++i) count += slots[i] || spatial[i];
    out.put(count);
    for (size_t i = 0; i < slots.size(); ++i) {
        const auto& l1 = slots[i];
        const auto& l3 = spatial[i];
        if (!l1 && !l3) continue;
        out.put(static_cast<uint8_t>(i));
        out.put(static_cast<uint8_t>((l1 ? 1 : 0) | (l3 ? 2 : 0)));
        out.put(static_cast<uint8_t>(l3 ? l3->grid : 0));
        if (l1) {
            out.array(cv::Mat(l1->A.value_or(cv::Matx22d::zeros())), 2);
            out.array(cv::Mat(l1->b.t()), 1);
            out.array(l1->U, 2);
            out.array(l1->mu, 1);
            out.array(l1->sd, 1);
            out.array(cv::Mat(1, 1, CV_64F, cv::Scalar(l1->max_delta)), 1);
            out.range(l1->x_range);
            out.range(l1->f_range);
        }
        if (l3) {
            out.array(l3->mu, 1);
            out.array(l3->sd, 1);
            out.array(l3->W1, 2);
            out.array(l3->c, 1);
            out.array(l3->W2, 2);
            out.array(l3->b2, 1);
            out.array(l3->W3, 2);
            out.array(l3->b3, 1);
            out.range(l3->d_range);
        }
    }
    out.put(crc_of(out.bytes));
    return base64_encode(out.bytes);
}

GazeRefinement GazeRefinement::from_payload(std::string_view text) {
    const std::string bytes = base64_decode(text);
    constexpr size_t kHeader = 3 + 1 + kKeyBytes + 4 * 2 + 1;
    if (bytes.size() < kHeader + 4) damaged();
    const std::string_view body = std::string_view(bytes).substr(0, bytes.size() - 4);
    if (Reader(std::string_view(bytes).substr(body.size())).get<uint32_t>() != crc_of(body)) damaged();
    Reader in(body);
    const bool known = in.take(3) == kMagic;
    const int version = in.get<uint8_t>();
    if (!known || (version != 2 && version != 3)) throw std::runtime_error("unknown gaze refinement format");
    const bool ranges = version >= 3;

    GazeRefinement out;
    for (size_t i = 0; i < kKeyBytes; ++i) out.model += fmt::format("{:02x}", in.get<uint8_t>());
    if (const int dim = in.get<uint16_t>()) out.feat_dim = dim;
    const int channels = in.get<uint16_t>(), height = in.get<uint16_t>(), width = in.get<uint16_t>();
    if (channels) out.tap_shape = {channels, height, width};
    const int count = in.get<uint8_t>();
    for (int i = 0; i < count; ++i) {
        const size_t index = in.get<uint8_t>();
        const int flags = in.get<uint8_t>();
        const int grid = in.get<uint8_t>();
        if (index >= out.slots.size()) damaged();
        if (flags & 1) {
            ResidualAdapter l1;
            l1.A = cv::Matx22d(to_double(in.array(2, 2, 2)));
            const cv::Mat b = in.array(1, 1, 2);
            l1.b = {b.at<float>(0), b.at<float>(1)};
            l1.U = to_double(in.array(2, -1, 2));
            l1.mu = to_double(in.array(1, 1, l1.U.rows));
            l1.sd = to_double(in.array(1, 1, l1.U.rows));
            l1.max_delta = in.array(1, 1, 1).at<float>(0);
            if (ranges) {
                l1.x_range = in.range();
                l1.f_range = in.range();
            }
            out.slots[index] = std::move(l1);
        }
        if (flags & 2) {
            SpatialAdapter l3;
            l3.mu = in.array(1, 1, -1);
            l3.sd = in.array(1, 1, l3.mu.cols);
            l3.W1 = in.array(2, l3.mu.cols, -1);
            l3.c = in.array(1, 1, l3.W1.cols);
            l3.W2 = in.array(2, -1, -1);
            l3.b2 = in.array(1, 1, l3.W2.cols);
            l3.W3 = in.array(2, l3.W2.cols, 2);
            l3.b3 = in.array(1, 1, 2);
            l3.grid = grid;
            if (ranges) l3.d_range = in.range();
            out.spatial[index] = std::move(l3);
        }
    }
    if (!in.done()) damaged();
    return out;
}

std::string model_key(std::string_view model) { return sha256_hex(model).substr(0, 2 * kKeyBytes); }

// ---- The expression refinement ----

double LidSurface::open_at(cv::Point2d gaze) const {
    double x = without_nan(gaze.x), y = without_nan(gaze.y);
    if (box) {
        x = clip(x, (*box)[0], (*box)[1]);
        y = clip(y, (*box)[2], (*box)[3]);
    }
    const double open = o[0] + o[1] * x + o[2] * std::max(y, 0.0) + o[3] * std::min(y, 0.0) + o[4] * x * x + o[5] * y * y;
    return clip(open, closed + kLidSurfaceEps, 1.0);
}

double LidSurface::apply(double lid, cv::Point2d gaze) const {
    const double open = open_at(gaze);
    if (lid <= open) return kLidNeutral * clip((lid - closed) / std::max(open - closed, kLidSurfaceEps), 0.0, 1.0);
    return kLidNeutral + (1.0 - kLidNeutral) * clip((lid - open) / std::max(1.0 - open, kLidSurfaceEps), 0.0, 1.0);
}

Expression EyeExpressionRefinement::apply(Expression raw, cv::Point2d gaze) const {
    raw.brow = anchor_neutral(raw.brow, brow_neutral, kBrowNeutral);
    if (surface) raw.lid = surface->apply(raw.lid, gaze);
    return raw;
}

double EyeExpressionRefinement::apply_pupil(double pupil, bool present, double lid) const {
    if (!pupil_range || !present || lid < kPupilMinLid || !std::isfinite(pupil)) return pupil;
    const auto [bright, dim] = *pupil_range;
    const double t = (pupil - bright) / std::max(dim - bright, kPupilMinRange);
    return clip(kPupilBrightTarget + t * (kPupilDimTarget - kPupilBrightTarget), 0.0, 1.0);
}

Json ExpressionRefinement::to_json() const {
    Json eyes = Json::object();
    if (left) eyes["l"] = eye_to_json(*left);
    if (right) eyes["r"] = eye_to_json(*right);
    return {{"format", kFormat},
            {"model", model ? Json(*model) : Json()},
            {"feat_dim", feat_dim ? Json(*feat_dim) : Json()},
            {"eyes", std::move(eyes)}};
}

ExpressionRefinement ExpressionRefinement::from_json(const Json& json) {
    const Json* format = field(json, "format");
    if (!format || format->get<int>() != kFormat) throw std::runtime_error("unknown expression refinement format");
    ExpressionRefinement out;
    if (const Json* model = field(json, "model")) out.model = model->get<std::string>();
    if (const Json* dim = field(json, "feat_dim")) out.feat_dim = dim->get<int>();
    if (const Json* eyes = field(json, "eyes")) {
        if (const auto eye = eyes->find("l"); eye != eyes->end()) out.left = eye_from_json(*eye);
        if (const auto eye = eyes->find("r"); eye != eyes->end()) out.right = eye_from_json(*eye);
    }
    return out;
}

// ---- Recorded passes ----

std::vector<PassRecord> frames_between(std::span<const PassRecord> frames, double start, double end) {
    std::vector<PassRecord> out;
    std::copy_if(frames.begin(), frames.end(), std::back_inserter(out), [&](const PassRecord& f) { return start <= f.t && f.t <= end; });
    return out;
}

std::map<int, std::vector<std::pair<double, double>>> capture_windows(std::span<const CaptureEvent> events) {
    std::map<int, std::vector<std::pair<double, double>>> windows;
    std::map<int, double> open;
    for (const CaptureEvent& event : events) {
        if (!event.key.is_number_integer()) continue;
        const int dot = event.key.get<int>();
        if (event.kind == "capture") {
            open[dot] = event.t;
        } else if (event.kind == "captured") {
            if (const auto it = open.find(dot); it != open.end()) {
                windows[dot].emplace_back(it->second, event.t);
                open.erase(it);
            }
        }
    }
    return windows;
}

// ---- The guided expression run ----

std::vector<CaptureStep> expression_steps(bool pupil) {
    std::vector<CaptureStep> steps;
    constexpr double kNeutralDots[][2] = {{0.0, 0.0}, {-0.5, 0.0}, {0.5, 0.0}, {0.0, 0.5}, {0.0, -0.5}};
    for (const auto& [x, y] : kNeutralDots) steps.push_back({kStepNeutral, "refine.neutral", {x, y}, 1.0, 1.5});
    steps.push_back({kStepClosed, "refine.closed", {}, 1.5, 1.5});
    if (pupil) {
        steps.push_back({kStepPupilBright, "refine.pupil_bright", {}, 4.0, 2.0});
        steps.push_back({kStepPupilDim, "refine.pupil_dim", {}, 4.0, 2.0});
    }
    return steps;
}

ExpressionCaptureController::ExpressionCaptureController(std::vector<CaptureStep> steps)
    : steps_(std::move(steps)), phase_(steps_.empty() ? Phase::Done : Phase::Prompt) {}

std::vector<CaptureAction> ExpressionCaptureController::tick(double now) {
    using Kind = CaptureAction::Kind;
    std::vector<CaptureAction> actions;
    while (!done()) {
        const CaptureStep& step = steps_[index_];
        if (phase_ == Phase::Prompt) {
            actions.push_back({Kind::Text, step.text_key, {}});
            actions.push_back({Kind::Dot, {}, step.dot});
            phase_ = Phase::Settle;
            phase_started_.reset();
            break;
        }
        if (!phase_started_) phase_started_ = now;
        if (phase_ == Phase::Settle) {
            if (now - *phase_started_ < step.settle_s) break;
            actions.push_back({Kind::Capture, step.name, {}});
            phase_ = Phase::Capture;
            phase_started_ = now;
        } else {
            if (now - *phase_started_ < step.capture_s) break;
            windows_[step.name].emplace_back(*phase_started_, now);
            actions.push_back({Kind::Captured, step.name, {}});
            ++index_;
            phase_ = index_ < steps_.size() ? Phase::Prompt : Phase::Done;
        }
    }
    if (done()) actions.push_back({Kind::Done, {}, {}});
    return actions;
}

StepFrames ExpressionCaptureController::step_frames(std::span<const PassRecord> frames) const {
    StepFrames out;
    for (const auto& [name, windows] : windows_) {
        for (const auto& [start, end] : windows) {
            auto found = frames_between(frames, start, end);
            auto& all = out[name];
            all.insert(all.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
        }
    }
    return out;
}

}  // namespace etvr::refinement

namespace etvr {

using namespace refinement;

namespace {

const log::Logger logger("next_refinement");

std::string shown(const std::optional<int>& value) { return value ? std::to_string(*value) : "None"; }

}  // namespace

NextRefinement::NextRefinement(std::string model, std::optional<int> feat_dim, std::optional<std::array<int, 3>> tap_shape)
    : model_(std::move(model)), model_key_(refinement::model_key(model_)), feat_dim_(feat_dim), tap_shape_(tap_shape) {}

void NextRefinement::sync(const Settings& settings) {
    std::lock_guard lock(sync_mutex_);
    if (synced_ && settings.next_refine_gaze == gaze_source_ && settings.next_refine_expression == expression_source_) return;
    const auto parse = [](const char* what, const auto& load) -> decltype(load()) {
        try {
            return load();
        } catch (const std::exception& e) {
            logger.warning("NEXT refinement: ignoring the stored {} refinement ({}).", what, e.what());
            return nullptr;
        }
    };
    set_gaze(parse("gaze", [&]() -> GazeState {
        const auto& source = settings.next_refine_gaze;
        return source && !source->empty() ? std::make_shared<const GazeRefinement>(GazeRefinement::from_payload(*source)) : nullptr;
    }));
    set_expression(parse("expression", [&]() -> ExpressionState {
        const auto& source = settings.next_refine_expression;
        return source && !source->empty() ? std::make_shared<const ExpressionRefinement>(ExpressionRefinement::from_json(*source))
                                          : nullptr;
    }));
    gaze_source_ = settings.next_refine_gaze;
    expression_source_ = settings.next_refine_expression;
    synced_ = true;
}

NextRefinement::GazeState NextRefinement::gaze() const {
    std::lock_guard lock(mutex_);
    return gaze_.state;
}

NextRefinement::ExpressionState NextRefinement::expression() const {
    std::lock_guard lock(mutex_);
    return expression_.state;
}

void NextRefinement::set_gaze(GazeState state) {
    const bool ok = state && matches(*state);
    std::lock_guard lock(mutex_);
    gaze_.state.swap(state);
    gaze_.ok = ok;
}

void NextRefinement::set_expression(ExpressionState state) {
    const bool ok = state && matches(*state);
    std::lock_guard lock(mutex_);
    expression_.state.swap(state);
    expression_.ok = ok;
}

bool NextRefinement::matches(const GazeRefinement& state) const {
    const bool same = state.model == model_key_ && state.feat_dim.value_or(0) == feat_dim_.value_or(0) &&
                      (!state.has_spatial() || state.tap_shape == tap_shape_);
    if (!same) warn_mismatch("GazeRefinement", state.model, state.feat_dim);
    return same;
}

bool NextRefinement::matches(const ExpressionRefinement& state) const {
    const bool same = state.model == model_;
    if (!same) warn_mismatch("ExpressionRefinement", state.model.value_or("None"), state.feat_dim);
    return same;
}

void NextRefinement::warn_mismatch(const char* what, const std::string& model, std::optional<int> feat_dim) const {
    {
        std::lock_guard lock(mutex_);
        if (!warned_.insert(fmt::format("{}\n{}\n{}", what, model, shown(feat_dim))).second) return;
    }
    logger.info(
        "NEXT refinement: the stored {} was fitted on model {} (features {}), this is {} (features {}); it is off. Run it again on "
        "this model.",
        what, model, shown(feat_dim), model_, shown(feat_dim_));
}

bool NextRefinement::expression_active(EyeId eye) const {
    if (expression_suspended_) return false;
    std::lock_guard lock(mutex_);
    if (!expression_.ok) return false;
    const auto& state = eye == EyeId::Left ? expression_.state->left : expression_.state->right;
    return state && state->surface;
}

void NextRefinement::start_recording() {
    std::lock_guard lock(mutex_);
    recording_.emplace();
}

std::vector<PassRecord> NextRefinement::stop_recording() {
    std::lock_guard lock(mutex_);
    std::vector<PassRecord> frames;
    if (recording_) frames.swap(*recording_);
    recording_.reset();
    return frames;
}

void NextRefinement::process(NextOutputs& outputs, double gaze_y_sign, EyesValid valid, double now) {
    constexpr size_t kMaxValues = 12;
    const size_t count = outputs.values.size();
    if (count < 8 || count > kMaxValues) return;
    const cv::Mat* feat = usable_features(outputs.feat) ? &outputs.feat : nullptr;
    const cv::Mat* tap = usable_tap(outputs.tap) ? &outputs.tap : nullptr;

    GazeState gaze_state;
    ExpressionState expression_state;
    bool recording = false;
    {
        std::lock_guard lock(mutex_);
        if (gaze_.ok && feat && !gaze_suspended_) gaze_state = gaze_.state;
        if (expression_.ok && !expression_suspended_) expression_state = expression_.state;
        recording = recording_.has_value();
    }
    if (!recording && !gaze_state && !expression_state) return;

    std::array<double, kMaxValues> buffer;
    const std::span<double> vec(buffer.data(), count);
    std::copy(outputs.values.begin(), outputs.values.end(), vec.begin());
    const auto flip_y = [&] {
        for (const size_t i : {size_t{7}, size_t{9}, size_t{11}}) {
            if (i == 7 || count >= 12) vec[i] *= gaze_y_sign;
        }
    };
    flip_y();

    if (recording) {
        PassRecord record;
        record.t = now;
        record.vec.assign(vec.begin(), vec.end());
        if (feat) record.feat = *feat;
        record.valid = valid;
        if (outputs.pupil) record.pupil = {(*outputs.pupil)[0], (*outputs.pupil)[1]};
        if (tap) tap->convertTo(record.tap, CV_16F);
        std::lock_guard lock(mutex_);
        if (recording_) recording_->push_back(std::move(record));
    }
    if (!gaze_state && !expression_state) return;

    if (expression_state) {
        const cv::Point2d gaze(vec[6], vec[7]);
        const auto correct = [&](const std::optional<EyeExpressionRefinement>& eye, size_t index) {
            double* values = vec.data() + 3 * index;
            const double raw_lid = values[1];
            const Expression out = eye->apply({values[0], raw_lid, values[2]}, gaze);
            values[0] = out.brow;
            values[1] = out.lid;
            values[2] = out.squeeze;
            if (outputs.pupil) {
                float& pupil = (*outputs.pupil)[index];
                pupil = static_cast<float>(eye->apply_pupil(pupil, true, raw_lid));
            }
        };
        if (expression_state->left && valid.left) correct(expression_state->left, 0);
        if (expression_state->right && valid.right) correct(expression_state->right, 1);
    }
    if (gaze_state) correct_gaze(*gaze_state, vec, *feat, valid, tap);
    flip_y();
    std::transform(vec.begin(), vec.end(), outputs.values.begin(), [](double v) { return static_cast<float>(v); });
}

}  // namespace etvr
