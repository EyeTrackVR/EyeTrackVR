#include "next/next_session.hpp"

#include <algorithm>
#include <filesystem>
#include <stdexcept>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "next/next_parts.hpp"

namespace etvr {
namespace {

const log::Logger logger("next_model");

int find_output(const std::vector<TensorInfo>& outputs, std::string_view name) {
    const auto found = std::find_if(outputs.begin(), outputs.end(), [&](const TensorInfo& output) { return output.name == name; });
    return found == outputs.end() ? -1 : static_cast<int>(found - outputs.begin());
}

// The outputs of one pass have a batch dimension of 1 in front. Empty when the shape is another one
cv::Mat without_batch(const Tensor& tensor, int dims) {
    cv::Mat result;
    if (static_cast<int>(tensor.shape.size()) != dims + 1 || tensor.shape[0] != 1 || tensor.data.empty()) return result;
    std::vector<int> shape;
    for (int i = 1; i <= dims; i++) shape.push_back(static_cast<int>(tensor.shape[i]));
    result.create(dims, shape.data(), CV_32F);
    std::copy(tensor.data.begin(), tensor.data.end(), result.ptr<float>());
    return result;
}

}  // namespace

NextSession::NextSession(std::string path, std::unique_ptr<OnnxSession> session) : session_(std::move(session)) {
    if (session_->inputs().size() != 1) throw std::runtime_error(path + " is not a NEXT model: it takes several inputs");
    read_info(std::move(path), session_->inputs()[0], session_->outputs(), session_->metadata());
}

NextSession::NextSession(std::string path, const TensorInfo& input, Parts parts)
    : session_(std::move(parts.head)), encoders_(std::move(parts.encoders)), head_in_(std::make_unique<HeadInput>()) {
    read_info(std::move(path), input, session_->outputs(), session_->metadata());
}

void NextSession::read_info(std::string path, const TensorInfo& input, const std::vector<TensorInfo>& outputs,
                            const std::map<std::string, std::string>& metadata) {
    info_.path = std::move(path);
    const auto fail = [&](std::string_view why) {
        throw std::runtime_error(fmt::format("{} is not a NEXT model: {}", info_.path, why));
    };
    if (outputs.empty()) fail("no output");
    if (input.shape.size() != 4 || input.shape[1] < 3 || input.shape[1] % 3 != 0 || input.shape[3] < 1 || input.shape[2] != input.shape[3]) {
        fail("its input is no square picture");
    }
    info_.input_channels = static_cast<int>(input.shape[1]);
    info_.input_size = static_cast<int>(input.shape[3]);
    info_.half_input = input.type == TensorType::Float16;

    const auto text = [&](const char* key, const char* fallback) {
        const auto found = metadata.find(key);
        return found == metadata.end() ? std::string(fallback) : found->second;
    };
    const auto count = [&](const char* key, const char* fallback) {
        try {
            return std::max(1, std::stoi(text(key, fallback)));
        } catch (const std::logic_error&) {
            fail(fmt::format("{} is no number", key));
        }
        return 1;
    };
    info_.raw_input = text("preprocess", "") == "rgb-raw-0-255";
    info_.hybrid = text("hybrid", "") == "per-eye-gaze";
    info_.gaze_space = text("gaze_space", "norm");
    info_.temporal_frames = count("temporal_frames", "1");
    info_.frame_stride = count("frame_stride", "2");

    const int64_t values = outputs[0].shape.empty() ? 0 : outputs[0].shape.back();
    if ((values != 5 && values != 8 && values != 12) || (info_.hybrid && values < 8)) fail(fmt::format("it has {} outputs", values));
    info_.output_size = static_cast<int>(values);
    pupil_index_ = find_output(outputs, "pupil");
    info_.has_pupil = pupil_index_ >= 0;
    feat_index_ = find_output(outputs, "feat");
    if (feat_index_ >= 0) {
        const auto& shape = outputs[static_cast<size_t>(feat_index_)].shape;
        if (!shape.empty() && shape.back() >= 0) info_.feat_dim = static_cast<int>(shape.back());
    }
    tap_index_ = find_output(outputs, "tap");
    if (tap_index_ >= 0) {
        const auto& shape = outputs[static_cast<size_t>(tap_index_)].shape;
        if (shape.size() == 5 && *std::min_element(shape.begin() + 2, shape.end()) >= 0) {
            info_.tap_shape = {static_cast<int>(shape[2]), static_cast<int>(shape[3]), static_cast<int>(shape[4])};
        }
    }
    view_.type = input.type;
    view_.shape = {1, info_.input_channels, info_.input_size, info_.input_size};
}

NextOutputs NextSession::run(const cv::Mat& input) {
    const size_t expected = static_cast<size_t>(info_.input_channels) * info_.input_size * info_.input_size;
    if (input.type() != info_.input_type() || !input.isContinuous() || input.total() != expected) {
        throw std::runtime_error("The NEXT model takes another input");
    }
    if (in_parts()) {
        const size_t half = expected / 2;
        const int shape[] = {1, 3, info_.input_size, info_.input_size};
        const auto picture = [&](size_t eye) { return cv::Mat(4, shape, input.type(), input.data + eye * half * input.elemSize()); };
        const NextFeaturesPtr left = encode(0, picture(0)), right = encode(1, picture(1));
        return join(*left, *right);
    }
    view_.data = input.data;
    session_->run(view_, outputs_);
    return read_outputs();
}

NextFeaturesPtr NextSession::encode(size_t eye, const cv::Mat& picture) {
    const TensorView view{info_.half_input ? TensorType::Float16 : TensorType::Float32, picture.data,
                          {1, 3, info_.input_size, info_.input_size}};
    auto features = std::make_shared<NextFeatures>();
    encoders_[eye]->run(view, features->parts);
    if (features->parts.empty() || features->parts[0].data.empty()) throw std::runtime_error("The NEXT model gave too few outputs");
    features->present = features->parts[0].data[0] > 0.5f;
    return features;
}

NextOutputs NextSession::join(const NextFeatures& left, const NextFeatures& right) {
    HeadInput& in = *head_in_;
    // An eye without a picture has the features of the other one, as in the whole model
    const std::array<const NextFeatures*, 2> rows{left.present ? &left : &right, right.present ? &right : &left};
    in.present = {left.present ? 1.0f : 0.0f, right.present ? 1.0f : 0.0f};
    const size_t parts = left.parts.size() - 1;
    in.parts.resize(parts);
    in.views.resize(2 + parts);
    for (size_t eye = 0; eye < 2; ++eye) in.views[eye] = {TensorType::Float32, &in.present[eye], {1}};
    for (size_t i = 0; i < parts; ++i) {
        std::vector<float>& both = in.parts[i];
        both.clear();
        for (const NextFeatures* row : rows) both.insert(both.end(), row->parts.at(i + 1).data.begin(), row->parts[i + 1].data.end());
        std::vector<int64_t> shape = rows[0]->parts[i + 1].shape;
        shape.at(0) = 2;
        in.views[2 + i] = {TensorType::Float32, both.data(), std::move(shape)};
    }
    session_->run_all(in.views, outputs_);
    return read_outputs();
}

NextOutputs NextSession::read_outputs() {
    NextOutputs result;
    const std::vector<float>& values = outputs_.at(0).data;
    if (values.size() < static_cast<size_t>(info_.output_size)) throw std::runtime_error("The NEXT model gave too few outputs");
    result.values.assign(values.begin(), values.begin() + info_.output_size);
    const auto output = [&](int index) -> const Tensor* {
        const auto at = static_cast<size_t>(index);  // -1 is past the end
        return at < outputs_.size() ? &outputs_[at] : nullptr;
    };
    if (const Tensor* pupil = output(pupil_index_); pupil && pupil->data.size() >= 2) result.pupil = {pupil->data[0], pupil->data[1]};
    if (const Tensor* feat = output(feat_index_)) result.feat = without_batch(*feat, 2);
    if (const Tensor* tap = output(tap_index_)) result.tap = without_batch(*tap, 4);
    return result;
}

namespace {

// nullopt for a model that can't be split
std::optional<NextSession> load_parts(const std::string& model_path, const OnnxOptions& options, const std::vector<std::string>& providers) {
    const std::filesystem::path file = paths::resource(model_path);
    TensorInfo input;
    try {
        const onnx::Model model = onnx::Model::read(file);
        split_next_model(model);
        const onnx::Value& whole = model.inputs[0];
        input = {whole.name, whole.type == onnx::kFloat16 ? TensorType::Float16 : TensorType::Float32, whole.shape};
    } catch (const std::runtime_error& e) {
        logger.debug("{} runs as a whole: {}", model_path, e.what());
        return std::nullopt;
    }
    // Reads the file again for each part, which takes a few milliseconds, and so keeps none of it
    const auto split = [file] { return split_next_model(onnx::Model::read(file)); };
    const auto part = [&](const char* name) { return fmt::format("{} {}", paths::to_utf8(file.filename()), name); };
    const OnnxParts encoder{part("encoder"),
                            [split] { return std::vector<OnnxStep>{{split().encoder.file()}}; },
                            [split] {
                                const NextParts parts = split();
                                return std::vector<OnnxStep>{{parts.front.file(), true}, {parts.backbone.file()}};
                            }};
    const OnnxParts head{part("head"), [split] { return std::vector<OnnxStep>{{split().head.file()}}; }, {}};
    NextSession::Parts parts;
    parts.head = open_onnx_parts(head, options, providers);
    for (auto& session : parts.encoders) session = open_onnx_parts(encoder, options, providers);
    return NextSession(model_path, input, std::move(parts));
}

}  // namespace

NextSession load_next_session(const std::string& model_path, bool use_gpu, const std::string& component, int intra_threads) {
    OnnxOptions options;
    options.intra_threads = intra_threads;
    options.mem_pattern = false;
    // DirectML and the other accelerators run the whole model
    if (const std::vector<std::string> providers = wanted_providers(use_gpu); runs_parts(providers)) {
        if (std::optional<NextSession> session = load_parts(model_path, options, providers)) {
            logger.info("{} ONNX providers: ['{}']", component, fmt::join(providers, "', '"));
            return std::move(*session);
        }
    }
    return {model_path, create_inference_session(paths::resource(model_path), options, use_gpu, component, logger)};
}

}  // namespace etvr
