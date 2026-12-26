// Settings and their file, eyetrack_settings.json (config.py). The file format is shared with older releases
#pragma once
#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "core/eye.hpp"
#include "core/paths.hpp"

namespace etvr {

using Json = nlohmann::json;

// A JSON object in a setting. Copies share it, and headers with settings do without the whole JSON library
class JsonObject {
public:
    JsonObject();
    JsonObject(Json value);
    const Json& operator*() const { return *value_; }
    const Json* operator->() const { return value_.get(); }
    bool operator==(const JsonObject& other) const;

private:
    std::shared_ptr<const Json> value_;
};

inline constexpr int kConfigVersion = 9;
inline constexpr int kDefaultSync = 55;  // next_eye_coupling.DEFAULT_SYNC
inline constexpr double kDefaultLidCloseThreshold = 0.1;
inline constexpr double kDefaultLidWidenThreshold = 0.9;

// A camera: none, a UVC index, or an address (URL, COM port, /dev path, uvc:Name@Address, quest:, ...)
using CaptureSource = std::variant<std::monostate, int, std::string>;
bool has_source(const CaptureSource& source);  // index 0 is a source; "" is not
std::string source_text(const CaptureSource& source);  // "" for none
CaptureSource parse_source(std::string_view typed);  // what a typed camera address is stored as
std::string http_source_url(std::string_view address);

struct CameraConfig {
    bool gui_rotation_ui_padding = false;
    int rotation_angle = 0;
    int roi_window_x = 0;
    int roi_window_y = 0;
    int roi_window_w = 240;
    int roi_window_h = 240;
    std::optional<std::vector<int>> bigscreen_auto_crop_frame;  // the frame size the current ROI was derived from
    bool next_flip_h = false;                                   // mirror the picture for NEXT, after the rotation
    std::optional<std::array<double, 4>> next_crop;             // used only while gui_next_crop_enabled is on
    bool next_flip_v = false;
    int focal_length = 30;
    CaptureSource capture_source;
    std::optional<std::vector<double>> calib_axes;
    std::optional<std::vector<std::vector<double>>> calib_evecs;
    std::optional<std::vector<double>> calib_center;
    std::optional<double> calib_XOFF;
    std::optional<double> calib_YOFF;
    std::vector<std::vector<std::optional<double>>> calibration_points;
    std::vector<std::vector<std::optional<double>>> calibration_points_3d;
    bool next_classic_calibration_active = false;
    double leap_calibration_percentile_90 = 0;
    double leap_calibration_percentile_2 = 0;
    bool leap_calibrated = false;
    int leap_lid_metric_version = 1;
    int leap_calib_request_seq = 0;  // bumped by the "Redo Eyelid Calib" button
    std::optional<std::vector<double>> next_smartcal_w;
    std::optional<std::vector<double>> next_smartcal_b;
    std::optional<std::string> next_smartcal_warp;
    std::optional<std::string> next_smartcal_gaze_space;
    std::optional<double> next_smartcal_lid_neutral;
    std::optional<double> next_smartcal_brow_neutral;
    std::optional<std::string> next_smartcal_model;
};

struct Settings {
    bool gui_flip_x_axis_left = false;
    bool gui_flip_x_axis_right = false;
    bool gui_flip_y_axis = false;
    bool gui_RANSAC3D = false;
    bool gui_AHRAC = false;
    bool gui_DADDY = false;
    bool gui_LEAP = false;
    // NEXT end-to-end model
    bool gui_NEXT = true;
    // Apply each camera's next_crop and next_flip_v before NEXT (next_flip_h always applies)
    bool gui_next_crop_enabled = false;
    // Retired: the separate "NEXT BSB (stereo)" tracker, folded into gui_NEXT by the v4 config migration
    bool gui_NEXT_BSB = false;
    // gui_NEXT_calibration is gone: Smart Calib is now tied to the tracker
    bool gui_NEXT_calib_lids_brows = true;
    // Keep each Smart Calib run in logs/smartcal: numbers only, the newest 20 runs
    bool gui_NEXT_smartcal_recording = true;
    std::optional<std::string> next_refine_gaze;
    std::optional<JsonObject> next_refine_expression;
    bool gui_NEXT_refine_pupil = false;
    // Left/right sync on the shared NEXT model, 0..100 per channel
    int gui_NEXT_lid_sync = kDefaultSync;
    int gui_NEXT_brow_sync = kDefaultSync;
    // What the avatar's eyes get from the shared Hybrid model
    std::string gui_NEXT_gaze_mode = "fused";
    std::string gui_NEXT_dominant_eye = "left";
    // Hold vertical gaze while the lids hide the pupil, for users whose gaze goes wrong when they squint
    bool gui_NEXT_squint_y_hold = false;
    // Headset (HMD) the models were trained for: ETVR / BSB / PSVR (shown as PSVR/TOBII)
    std::string gui_model_variant = "ETVR";
    // NEXT model size within that headset's family, lightest to best: LITE / NORMAL / LARGE / XL
    std::string gui_model_size = "NORMAL";
    // True once the user has manually picked a model variant
    bool gui_model_variant_user_set = false;
    int gui_max_tracking_speed = 60;
    // Multipliers on the final gaze output (0..2), set in Advanced
    double gui_gaze_scale_x = 1.0;
    double gui_gaze_scale_y = 1.0;
    // Raw OneEuroFilter parameters
    std::string gui_min_cutoff = "0.003162";
    // Advanced: the two filter values are typed in directly and the Smoothing Intensity slider no longer derives them
    bool gui_one_euro_manual = false;
    std::string gui_speed_coefficient = "1.5250";
    int gui_smoothing_intensity = 50;
    // "auto" (the Steam Frame default) sends to the PC Steam streams from; see osc/streaming_target.py
    std::string gui_osc_address = "127.0.0.1";
    bool gui_osc_auto_on_frame = false;  // the one-time switch to "auto" on a Frame is done
    int gui_osc_port = 9000;
    int gui_osc_receiver_port = 9001;
    // Look for the EyeTrackVR Quest app on the LAN (quest_link)
    bool gui_quest_link = true;
    std::string gui_osc_recenter_address = "/avatar/parameters/etvr_recenter";
    std::string gui_osc_recalibrate_address = "/avatar/parameters/etvr_recalibrate";
    bool gui_recenter_eyes = false;
    bool gui_3d_calibration = false;
    bool grab_3d_point = false;
    int tracker_single_eye = 0;
    int gui_AHRACP = 1;
    int gui_DADDYP = 5;
    int gui_RANSAC3DP = 6;
    int gui_LEAPP = 8;
    int gui_thresh_add = 11;
    bool gui_update_check = true;
    // Also offer pre-release (beta) versions
    bool gui_update_beta = false;
    std::string gui_update_skip_version = "";
    // Receive OSC from VRChat (in-game recenter and recalibrate)
    bool gui_ROSC = true;
    // Receive on any free port and let VRChat find it via OSCQuery (mDNS) instead of gui_osc_receiver_port
    bool gui_osc_oscquery = true;
    int ibo_average_output_samples = 0;
    double leap_lid_close_threshold = kDefaultLidCloseThreshold;
    double leap_lid_widen_threshold = kDefaultLidWidenThreshold;
    double leap_lid_close_threshold_left = kDefaultLidCloseThreshold;
    double leap_lid_close_threshold_right = kDefaultLidCloseThreshold;
    double leap_lid_widen_threshold_left = kDefaultLidWidenThreshold;
    double leap_lid_widen_threshold_right = kDefaultLidWidenThreshold;
    double leap_lid_min_calibration_span = 0.02;
    int leap_calibration_duration = 15;
    int calibration_duration = 15;
    std::string osc_right_eye_close_address = "/avatar/parameters/RightEyeLidExpandedSqueeze";
    std::string osc_left_eye_close_address = "/avatar/parameters/LeftEyeLidExpandedSqueeze";
    std::string osc_left_eye_x_address = "/avatar/parameters/LeftEyeX";
    std::string osc_right_eye_x_address = "/avatar/parameters/RightEyeX";
    std::string osc_eyes_y_address = "/avatar/parameters/EyesY";
    std::string osc_eyes_pupil_dilation_address = "/avatar/parameters/EyesDilation";
    bool osc_invert_eye_close = false;
    // gui_disable_gui (the GUI OFF button) is gone; old configs may still carry the key and pydantic ignores it
    bool gui_right_eye_dominant = false;
    bool gui_left_eye_dominant = false;
    // Off by default: velocity-based falloff mirrors the cleaner eye when the two tracked positions diverge
    bool gui_outer_side_falloff = false;
    double gui_eye_dominant_diff_thresh = 0.3;
    // Eyelid openness from the NEXT model while DADDY, AHRAC or RANSAC 3D tracks the gaze
    bool gui_NEXT_lid = false;
    bool gui_osc_vrcft_v1 = false;
    bool gui_osc_vrcft_v2 = false;
    bool gui_vrc_native = false;
    // Default output mode: send Unified Expressions straight to VRChat via the embedded PY-VRCFT port, replacing VRCFT
    bool gui_pyvrcft = true;
    // In pyVRCFT mode, also send VRChat's native face tracking payload to avatars built with the SDK's face tracking
    bool gui_pyvrcft_native_face = true;
    // Also share gaze with foveated rendering tools on this PC, alongside any output mode above
    bool gui_foveation_gaze = true;
    // Per-game DFR for SteamVR games: the PimaxMagic4All folder, and each game's choice by SteamVR app key: {"enabled"
    std::string gui_dfr_tool_dir = "";
    JsonObject gui_dfr_games;
    // Turn per-game DFR on by itself in games with no saved choice
    bool gui_dfr_auto_enable = false;
    // EyeTrackVR's panel in the SteamVR dashboard
    bool gui_vr_dashboard = true;
    bool gui_pupil_dilation = false;
    int gui_VRCFTModulePort = 8889;
    std::string gui_VRCFTModuleIPAddress = "127.0.0.1";
    // Gaze limits (degrees): the eye rotation that output gaze +-1 stands for
    double gui_gaze_yaw_max_deg = 40.0;
    double gui_gaze_pitch_up_deg = 15.0;
    double gui_gaze_pitch_down_deg = 40.0;
    bool gui_ShouldEmulateEyeWiden = false;
    bool gui_ShouldEmulateEyeSquint = false;
    bool gui_ShouldEmulateEyebrows = false;
    double gui_WidenThresholdV1_min = 0.60;
    double gui_WidenThresholdV1_max = 1;
    double gui_WidenThresholdV2_min = 0.60;
    double gui_WidenThresholdV2_max = 1.05;
    double gui_SqueezeThresholdV1_min = 0.07;
    double gui_SqueezeThresholdV1_max = 0.5;
    double gui_SqueezeThresholdV2_min = 0.07;
    double gui_SqueezeThresholdV2_max = -1;
    double gui_EyebrowThresholdRising = 0.8;
    double gui_EyebrowThresholdLowering = 0.15;
    double gui_OutputMultiplier = 1;
    bool gui_use_module = false;
    // Offer to send through VRCFaceTracking when it runs next to the pyVRCFT output; No turns it off
    bool gui_vrcft_offer = true;
    // With the pyVRCFT output: take Project Babble's mouth tracking on its OSC port and send it with the eyes
    bool gui_babble = false;
    int gui_babble_port = 8888;
    // Offer that when the Babble app runs without VRCFaceTracking; No turns it off
    bool gui_babble_offer = true;
    bool gui_use_gpu = true;  // simple checkbox vs drop down with cuda, openvino etc
    // Draw the window on the GPU, applied at startup. The Python app does not know it. Off on macOS, where it takes 270 MB
    // more memory and saves no CPU time
#ifdef __APPLE__
    bool gui_gpu_drawing = false;
#else
    bool gui_gpu_drawing = true;
#endif
    bool gui_openvr_autostart = false;
    // Run in background: start minimized at sign-in, minimize to the tray
    bool gui_background_mode = false;
    // Always "classic" (ellipse calibration); nothing reads it
    std::string calib_mode = "classic";
    bool gui_use_overlay_cal = true;
    // Setup mode picked on the Tracking tab
    std::string gui_setup_mode = "etvr";
    // The first-run setup wizard (setup_wizard.py) was finished or skipped
    bool gui_setup_wizard_done = false;
    // UI language, as a locale code matching a file in the lang/ folder (e.g. "en", "es")
    std::string gui_language = "en";
    // Light theme instead of the default dark one (ui_theme); applied at startup
    bool gui_light_mode = false;
    // True once the user has accepted the notice shown on first opening an Advanced settings page
    bool gui_advanced_acknowledged = false;
};

struct Config {
    int version = kConfigVersion;
    CameraConfig right_eye;
    CameraConfig left_eye;
    CameraConfig bsb2e;
    Settings settings;
    EyeId eye_display_id = EyeId::Right;

    CameraConfig& eye(EyeId id) { return id == EyeId::Left ? left_eye : right_eye; }
    const CameraConfig& eye(EyeId id) const { return id == EyeId::Left ? left_eye : right_eye; }
};

using ConfigPtr = std::shared_ptr<const Config>;

// JSON with the field names above. from_json starts from the defaults; invalid fields keep them and are named in dropped
Json to_json(const Config& config);
Config config_from_json(Json data, std::vector<std::string>* dropped = nullptr);
Json migrate_config(Json data);
Json settings_to_json(const Settings& settings);

// The one live configuration. Readers take a snapshot (cheap, any thread) and never see a half-made change
class ConfigStore {
public:
    // Keys that changed, with their new values
    using Listener = std::function<void(const Json& changes)>;

    explicit ConfigStore(paths::fs::path directory = paths::user_data_dir());
    ConfigStore(const ConfigStore&) = delete;

    void load();
    ConfigPtr get() const;
    // Changes the configuration. Tells no listener; call save() (or pass true) to keep it
    void edit(const std::function<void(Config&)>& change, bool save = false);
    // Settings by name, e.g. {{"gui_NEXT", true}}. Listeners hear about them
    void update(const Json& settings, bool save = false);
    // Does nothing when the file already holds the configuration. False when it can't be written:
    // that is logged, and the settings still hold until the app ends
    bool save(bool write_backup = true);
    void disable_saving();
    void add_listener(Listener listener);

    paths::fs::path file() const { return directory_ / "eyetrack_settings.json"; }
    paths::fs::path backup_file() const { return directory_ / "eyetrack_settings.backup"; }

private:
    void notify(const Json& changes);
    void keep_corrupt_copy() const;

    paths::fs::path directory_;
    mutable std::mutex mutex_;  // current_ and listeners_
    std::mutex write_mutex_;    // one change at a time
    std::mutex save_mutex_;
    ConfigPtr current_;
    std::vector<Listener> listeners_;
    bool saving_disabled_ = false;
};

}  // namespace etvr
