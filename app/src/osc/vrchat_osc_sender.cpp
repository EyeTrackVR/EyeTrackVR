#include "osc/vrchat_osc_sender.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>

namespace etvr {
namespace {

constexpr double kNoData = 621;  // a gaze y no eye reports: this eye has not delivered yet
constexpr int kBurst = 5;

double clamp01(double value) { return std::min(std::max(value, 0.0), 1.0); }  // NaN stays NaN

const std::string kEyesClosed = "/tracking/eye/EyesClosedAmount";
const std::string kLeftRightVec = "/tracking/eye/LeftRightVec";
#define ETVR_V2(name) const std::string k##name = "/avatar/parameters/v2/" #name
ETVR_V2(EyeX);
ETVR_V2(EyeY);
ETVR_V2(EyeLid);
ETVR_V2(EyeSquint);
ETVR_V2(PupilDilation);
ETVR_V2(EyeLeftX);
ETVR_V2(EyeLeftY);
ETVR_V2(EyeRightX);
ETVR_V2(EyeRightY);
ETVR_V2(EyeLidLeft);
ETVR_V2(EyeLidRight);
ETVR_V2(EyeSquintLeft);
ETVR_V2(EyeSquintRight);
ETVR_V2(CheekSquintLeft);
ETVR_V2(CheekSquintRight);
ETVR_V2(BrowExpression);
ETVR_V2(BrowExpressionLeft);
ETVR_V2(BrowExpressionRight);
#undef ETVR_V2

}  // namespace

UnifiedLid lid_to_unified(double lid) {
    return {clamp01(lid / kLidNormalOpen), clamp01((lid - kLidNormalOpen) / (kLidFullWide - kLidNormalOpen))};
}

double native_eyes_closed(double lid) { return 1.0 - lid_to_unified(lid).openness; }

std::optional<double> module_brow(double brow) {
    if (!std::isfinite(brow)) return std::nullopt;
    return clamp01(brow);
}

std::optional<double> brow_expression(double brow) {
    if (!std::isfinite(brow)) return std::nullopt;
    return std::max(-1.0, std::min(1.0, 2.0 * brow - 1.0));
}

struct VrchatOscSender::Impl {
    struct EyeState {
        double x = 0;
        double y = kNoData;
        double blink = 0.7;
        double dilation = 0;
        double squeeze = 0;
        double last_burst = -std::numeric_limits<double>::infinity();
    };
    struct Sent {
        double value = 0;
        double time = 0;
    };

    explicit Impl(MonotonicClock monotonic) : clock(std::move(monotonic)), one(1), vectors(6) {}

    MonotonicClock clock;
    EyeState left, right;
    bool single_eye = false;
    std::unordered_map<const OscClient*, std::unordered_map<std::string, Sent>> last_sent;
    OscArgs one, vectors;  // kept, so that sending allocates nothing

    // EyeId::Both shares the left eye's values and timer
    EyeState& slot(EyeId eye) { return eye == EyeId::Right ? right : left; }

    // -- sending

    bool send_now(OscClient& client, const std::string& address, double value) {
        one[0] = value;
        return client.send_message(address, one);
    }
    // An avatar parameter: an unchanged value is held back for kResendIntervalS, unless force
    void send(OscClient& client, const std::string& address, double value, bool force = false) {
        const double now = clock();
        auto& sent = last_sent[&client];
        const auto last = sent.find(address);
        if (!force && last != sent.end() && last->second.value == value && now - last->second.time < kResendIntervalS) return;
        if (!send_now(client, address, value)) return;
        if (last != sent.end()) {
            last->second = {value, now};
        } else {
            sent.emplace(address, Sent{value, now});
        }
    }
    void send_vectors(OscClient& client, double left_x, double left_y, double right_x, double right_y) {
        // The z values act like a scale
        vectors[0] = left_x, vectors[1] = left_y, vectors[2] = 1.0;
        vectors[3] = right_x, vectors[4] = right_y, vectors[5] = 1.0;
        client.send_message(kLeftRightVec, vectors);
    }

    // -- state

    void update(EyeId eye, const EyeInfo& info) {
        if (eye != EyeId::Left && eye != EyeId::Right) return;
        EyeState& state = slot(eye);
        state.x = info.x;
        state.y = info.y;
        state.blink = info.blink;
        state.dilation = info.pupil_dilation;
        state.squeeze = info.squeeze;
    }
    // This eye's values go to both eyes: one camera, or two of which only this one delivers
    bool mirrors(EyeId eye) const {
        if (single_eye) return true;
        if (eye == EyeId::Left) return left.y != kNoData && right.y == kNoData;
        if (eye == EyeId::Right) return right.y != kNoData && left.y == kNoData;
        return false;
    }
    bool burst_due(EyeId eye) {
        const double now = clock();
        if (now - slot(eye).last_burst <= kBlinkBurstIntervalS) return false;
        slot(eye).last_burst = now;
        return true;
    }

    // -- eyelids

    void avatar_lids_mirrored(EyeId eye, OscClient& client, const Settings& settings, const std::string& left_address,
                              const std::string& right_address) {
        const double lid = avatar_lid(settings, slot(eye).blink);
        send(client, left_address, lid);
        if (right_address != left_address) send(client, right_address, lid);
    }
    void avatar_lid_of(EyeId eye, OscClient& client, const Settings& settings, const std::string& left_address,
                       const std::string& right_address) {
        const std::string& address = eye == EyeId::Right ? right_address : left_address;
        const double blink = slot(eye).blink;
        const double other_blink = eye == EyeId::Left ? right.blink : left.blink;
        bool burst = false;
        if (blink == 0.0) {
            burst = burst_due(eye);
            for (int i = 0; burst && i < kBurst; ++i) send(client, address, avatar_lid(settings, blink), true);
            if (settings.gui_outer_side_falloff && other_blink == 0.0) {
                send(client, left_address, avatar_lid(settings, left.blink), true);
                send(client, right_address, avatar_lid(settings, right.blink), true);
            }
        }
        if (!burst) send(client, address, avatar_lid(settings, blink));
    }
    static double avatar_lid(const Settings& settings, double blink) { return settings.osc_invert_eye_close ? 1.0 - blink : blink; }

    bool native_burst(EyeId eye, OscClient& client, double blink) {
        if (!burst_due(eye)) return false;
        for (int i = 0; i < kBurst; ++i) send_now(client, kEyesClosed, native_eyes_closed(blink));
        return true;
    }
    void native_lid(EyeId eye, OscClient& client, const Settings& settings, bool mirrored) {
        const double blink = slot(eye).blink;
        // Two eyes share one value: the average, or it would flicker
        const double average = (right.blink + left.blink) / 2;
        if (mirrored) {
            // Between bursts a closed eye still goes out once per frame
            if (blink != 0.0 || !native_burst(eye, client, blink)) send_now(client, kEyesClosed, native_eyes_closed(blink));
        } else if (eye == EyeId::Left || eye == EyeId::Right) {
            send_now(client, kEyesClosed, native_eyes_closed(average));
            if (average == 0.0) {
                native_burst(eye, client, average);
                const double other_blink = eye == EyeId::Left ? right.blink : left.blink;
                if (settings.gui_outer_side_falloff && other_blink == 0.0) send_now(client, kEyesClosed, native_eyes_closed(average));
            }
        }
        if (eye == EyeId::Both) {
            if (right.blink == 0.0 || left.blink == 0.0) native_burst(eye, client, blink);
            send_now(client, kEyesClosed, native_eyes_closed(average));
        }
    }

    // -- output modes

    void output_native(EyeId eye, const EyeInfo& info, OscClient& client, const Settings& settings) {
        update(eye, info);
        const bool mirror = mirrors(eye);
        native_lid(eye, client, settings, mirror);
        if (mirror) {
            send_vectors(client, info.x, info.y, info.x, info.y);
        } else if (left.y != kNoData && right.y != kNoData) {  // else that eye would point straight up
            send_vectors(client, left.x, left.y, right.x, right.y);
        }
    }

    void output_v1(EyeId eye, const EyeInfo& info, OscClient& client, const Config& config) {
        const Settings& settings = config.settings;
        update(eye, info);
        if (mirrors(eye)) {
            send(client, settings.osc_left_eye_x_address, info.x);
            send(client, settings.osc_right_eye_x_address, info.x);
            send(client, settings.osc_eyes_y_address, info.y);
            send(client, settings.osc_eyes_pupil_dilation_address, info.pupil_dilation);
            avatar_lids_mirrored(eye, client, settings, settings.osc_left_eye_close_address, settings.osc_right_eye_close_address);
        } else if (eye == EyeId::Left || eye == EyeId::Right) {
            avatar_lid_of(eye, client, settings, settings.osc_left_eye_close_address, settings.osc_right_eye_close_address);
            send(client, eye == EyeId::Left ? settings.osc_left_eye_x_address : settings.osc_right_eye_x_address, info.x);
        }
        // One parameter for both eyes: the average
        if (config.eye_display_id == EyeId::Both && right.y != kNoData && left.y != kNoData) {
            send(client, settings.osc_eyes_y_address, (right.y + left.y) / 2);
            send(client, settings.osc_eyes_pupil_dilation_address, (right.dilation + left.dilation) / 2);
        }
    }

    void output_v2(EyeId eye, const EyeInfo& info, OscClient& client, const Settings& settings) {
        update(eye, info);
        if (mirrors(eye)) {
            send(client, kEyeX, info.x);
            send(client, kEyeY, info.y);
            send(client, kPupilDilation, info.pupil_dilation);
            for (const std::string* address : {&kCheekSquintLeft, &kCheekSquintRight, &kEyeSquintLeft, &kEyeSquintRight, &kEyeSquint}) {
                send(client, *address, info.squeeze);
            }
            avatar_lids_mirrored(eye, client, settings, kEyeLid, kEyeLid);
            if (!single_eye) {
                // Two cameras, one silent: also the per-eye parameters a two-eye avatar reads
                send(client, kEyeLeftX, info.x);
                send(client, kEyeLeftY, info.y);
                send(client, kEyeRightX, info.x);
                send(client, kEyeRightY, info.y);
                avatar_lids_mirrored(eye, client, settings, kEyeLidLeft, kEyeLidRight);
            }
        } else if (eye == EyeId::Left || eye == EyeId::Right) {
            const bool is_left = eye == EyeId::Left;
            avatar_lid_of(eye, client, settings, kEyeLidLeft, kEyeLidRight);
            send(client, is_left ? kEyeLeftX : kEyeRightX, info.x);
            if (info.y != kNoData) send(client, is_left ? kEyeLeftY : kEyeRightY, info.y);
            send(client, is_left ? kCheekSquintLeft : kCheekSquintRight, info.squeeze);
            send(client, is_left ? kEyeSquintLeft : kEyeSquintRight, info.squeeze);
            send(client, kPupilDilation, (left.dilation + right.dilation) / 2);
            send(client, kEyeSquint, (left.squeeze + right.squeeze) / 2);
        }
    }
};

VrchatOscSender::VrchatOscSender(MonotonicClock clock) : impl_(std::make_unique<Impl>(std::move(clock))) {}
VrchatOscSender::~VrchatOscSender() = default;

void VrchatOscSender::output_eye_info(EyeId eye, const EyeInfo& info, OscClient& client, const Config& config) {
    impl_->single_eye = is_single_eye(config.eye_display_id);
    if (config.settings.gui_osc_vrcft_v2) {
        impl_->output_v2(eye, info, client, config.settings);
    } else if (config.settings.gui_osc_vrcft_v1) {
        impl_->output_v1(eye, info, client, config);
    } else if (config.settings.gui_vrc_native) {
        impl_->output_native(eye, info, client, config.settings);
    }
}

void VrchatOscSender::output_eyebrow_info(EyeId eye, double brow, OscClient& client, const Config& config, bool to_module) {
    impl_->single_eye = is_single_eye(config.eye_display_id);
    const std::optional<double> value = to_module ? module_brow(brow) : brow_expression(brow);
    if (!value) return;  // hold the last brow
    if (impl_->single_eye) {
        impl_->send(client, kBrowExpression, *value);
        return;
    }
    const bool mirror = impl_->mirrors(eye);
    if (mirror || eye == EyeId::Left) impl_->send(client, kBrowExpressionLeft, *value);
    if (mirror || eye == EyeId::Right) impl_->send(client, kBrowExpressionRight, *value);
}

}  // namespace etvr
