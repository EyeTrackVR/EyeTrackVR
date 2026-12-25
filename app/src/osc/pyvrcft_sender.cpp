#include "osc/pyvrcft_sender.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <utility>

#include "core/log.hpp"
#include "osc/vrchat_osc_sender.hpp"

namespace etvr {
namespace {

using vrcft::Shape;
using vrcft::SingleEyeData;

const log::Logger logger("pyvrcft_sender");

// VRCFT carries pupils as a diameter in millimetres (v2/PupilDiameter* send mm * 0.1)
constexpr double kIrisDiameterMm = 11.7;
constexpr double kPupilRatioMin = 0.15, kPupilRatioMax = 0.70;

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// A value that is not finite leaves the last one
void hold(double& target, double value) {
    if (std::isfinite(value)) target = value;
}

}  // namespace

double dilation_to_mm(double dilation) {
    return kIrisDiameterMm * (kPupilRatioMin + std::clamp(dilation, 0.0, 1.0) * (kPupilRatioMax - kPupilRatioMin));
}

int pyvrcft_receive_port(const Settings& settings) {
    // The fixed port is VRCFaceTracking's default too
    if (settings.gui_ROSC || settings.gui_osc_oscquery) return 0;
    const int port = settings.gui_osc_receiver_port;
    if (port >= 1 && port <= 65535) return port;
    logger.warning("pyVRCFT: invalid OSC receiver port {}; relying on OSCQuery only", port);
    return 0;
}

VrcftClientOptions pyvrcft_client_options(const Settings& settings, const std::string& send_host, VrcftClientDeps deps) {
    VrcftClientOptions options;
    options.send_host = send_host;
    options.send_port = settings.gui_osc_port;
    options.recv_port = pyvrcft_receive_port(settings);
    options.native_face = settings.gui_pyvrcft_native_face;
    // Each starts with its first data: what nothing here tracks is left to VRChat or another app
    options.send_eyes = false;
    options.send_face = false;
    options.deps = std::move(deps);
    return options;
}

struct PyVrcftSender::Impl {
    // Eyes and Babble's mouth arrive on threads of their own
    mutable std::mutex mutex;
    std::shared_ptr<VrcftClient> client;
    vrcft::UnifiedTrackingData data;
    bool left_seen = false, right_seen = false;

    Impl() { data.eye_tracking_active = true; }  // so that avatars turn their eye tracking on

    void use(std::shared_ptr<VrcftClient> chosen, const vrcft::GazeLimits& limits) {
        std::lock_guard lock(mutex);
        client = std::move(chosen);
        data.limits = limits;
    }

    // The sides a sample of this eye drives: both with one camera, and while the other camera has sent nothing yet
    std::pair<bool, bool> sides(EyeId eye, EyeId display) const {
        const bool alone = left_seen != right_seen && (eye == EyeId::Left ? left_seen : eye == EyeId::Right && right_seen);
        if (is_single_eye(display) || alone) return {true, true};
        return {eye == EyeId::Left, eye == EyeId::Right};
    }

    void send_eyes() {
        client->set_send_eyes(true);
        client->update_tracking(data);
    }
};

PyVrcftSender::PyVrcftSender() : impl_(std::make_unique<Impl>()) {}
PyVrcftSender::~PyVrcftSender() { stop(); }

void PyVrcftSender::start(const Settings& settings, const std::string& send_host, VrcftClientDeps deps) {
    VrcftClientOptions options = pyvrcft_client_options(settings, send_host, std::move(deps));
    const int recv_port = options.recv_port;
    const auto client = std::make_shared<VrcftClient>(std::move(options));
    client->start();
    impl_->use(client, vrcft::gaze_limits(settings));
    logger.info("pyVRCFT sender started -> {}:{} (avatar changes from {})", send_host, settings.gui_osc_port,
                recv_port ? fmt::format("port {}", recv_port) : "OSCQuery");
}

void PyVrcftSender::attach(std::shared_ptr<VrcftClient> client, const vrcft::GazeLimits& limits) { impl_->use(std::move(client), limits); }

void PyVrcftSender::stop() {
    std::shared_ptr<VrcftClient> client;
    {
        std::lock_guard lock(impl_->mutex);
        client = std::exchange(impl_->client, nullptr);
    }
    if (!client) return;
    client->stop();
    logger.info("pyVRCFT sender stopped");
}

std::shared_ptr<VrcftClient> PyVrcftSender::client() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->client;
}

void PyVrcftSender::output_eye_info(EyeId eye, const EyeInfo& info, const Config& config) {
    // Not finite: every value keeps what it was
    UnifiedLid lid{kNaN, kNaN};
    double native_openness = kNaN;
    if (std::isfinite(info.blink)) {
        lid = lid_to_unified(config.settings.osc_invert_eye_close ? 1.0 - info.blink : info.blink);
        native_openness = lid_to_unified(info.blink).openness;
    }

    std::lock_guard lock(impl_->mutex);
    if (!impl_->client) return;
    impl_->left_seen |= eye == EyeId::Left;
    impl_->right_seen |= eye == EyeId::Right;
    vrcft::ShapeWeights& shapes = impl_->data.shapes;
    const auto apply = [&](SingleEyeData& data, Shape wide, Shape squint, Shape cheek) {
        hold(data.gaze_x, info.x);
        hold(data.gaze_y, info.y);
        hold(data.openness, lid.openness);
        if (std::isfinite(native_openness)) data.native_openness = native_openness;
        if (std::isfinite(info.pupil_dilation)) data.pupil_diameter_mm = dilation_to_mm(info.pupil_dilation);
        hold(shapes[wide], lid.wide);
        hold(shapes[squint], info.squeeze);
        hold(shapes[cheek], info.squeeze);
    };
    const auto [left, right] = impl_->sides(eye, config.eye_display_id);
    if (left) apply(impl_->data.left, Shape::EyeWideLeft, Shape::EyeSquintLeft, Shape::CheekSquintLeft);
    if (right) apply(impl_->data.right, Shape::EyeWideRight, Shape::EyeSquintRight, Shape::CheekSquintRight);
    impl_->send_eyes();
}

void PyVrcftSender::output_eyebrow_info(EyeId eye, double brow, const Config& config) {
    const std::optional<double> expression = brow_expression(brow);
    if (!expression) return;  // the last brow stays
    const double up = std::max(*expression, 0.0), down = std::max(-*expression, 0.0);

    std::lock_guard lock(impl_->mutex);
    if (!impl_->client) return;
    vrcft::ShapeWeights& shapes = impl_->data.shapes;
    const auto [left, right] = impl_->sides(eye, config.eye_display_id);
    if (left) {
        shapes[Shape::BrowInnerUpLeft] = shapes[Shape::BrowOuterUpLeft] = up;
        shapes[Shape::BrowLowererLeft] = shapes[Shape::BrowPinchLeft] = down;
    }
    if (right) {
        shapes[Shape::BrowInnerUpRight] = shapes[Shape::BrowOuterUpRight] = up;
        shapes[Shape::BrowLowererRight] = shapes[Shape::BrowPinchRight] = down;
    }
    impl_->send_eyes();
}

void PyVrcftSender::output_face(const FaceShapes& shapes, bool active) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->client) return;
    for (const auto& [shape, weight] : shapes) hold(impl_->data.shapes[shape], weight);
    impl_->data.expression_tracking_active = active;
    impl_->client->set_send_face(true);
    impl_->client->update_tracking(impl_->data);
}

vrcft::UnifiedTrackingData PyVrcftSender::data() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->data;
}

}  // namespace etvr
