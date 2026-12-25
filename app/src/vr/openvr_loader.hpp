// The OpenVR library, loaded at runtime, and the part of its API the app uses (pyopenvr).
// OpenVR's own namespace is ::vr, so nothing of ours may be called etvr::vr
#pragma once
#include <openvr.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "core/paths.hpp"

namespace etvr {

// Newer than the SDK header
inline constexpr auto kPropSupportsXrEyeGazeInteraction = static_cast<::vr::ETrackedDeviceProperty>(6009);  // bool

// what(): OpenVR's name for the error without its "VR", as pyopenvr's classes: "InitError_Init_NoServerForBackgroundApp",
// "ApplicationError_InvalidManifest", "OverlayError_KeyInUse"
struct OpenVrError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct OpenVrLibraryMissing : OpenVrError {  // no usable library in any of openvr_library_paths()
    using OpenVrError::OpenVrError;
};
struct OpenVrInitError : OpenVrError {
    OpenVrInitError(::vr::EVRInitError code, const std::string& name) : OpenVrError(name), code(code) {}
    ::vr::EVRInitError code;
};
struct OpenVrApplicationError : OpenVrError {
    OpenVrApplicationError(::vr::EVRApplicationError code, const std::string& name) : OpenVrError(name), code(code) {}
    ::vr::EVRApplicationError code;
};
struct OpenVrOverlayError : OpenVrError {
    OpenVrOverlayError(::vr::EVROverlayError code, const std::string& name) : OpenVrError(name), code(code) {}
    ::vr::EVROverlayError code;
};

struct OpenVrEvent {
    uint32_t type = 0;               // ::vr::EVREventType
    float mouse_x = 0, mouse_y = 0;  // of a mouse event: in the overlay's mouse scale, from the bottom left
};

// IVROverlay. Methods throw OpenVrOverlayError
class OpenVrOverlays {
public:
    using Handle = ::vr::VROverlayHandle_t;
    using Matrix34 = std::array<std::array<float, 4>, 3>;  // rows

    virtual ~OpenVrOverlays() = default;
    // {the panel, its tab's thumbnail}
    virtual std::pair<Handle, Handle> create_dashboard_overlay(const std::string& key, const std::string& name) = 0;
    virtual Handle create_overlay(const std::string& key, const std::string& name) = 0;
    virtual void destroy(Handle overlay) = 0;
    virtual void set_width(Handle overlay, float meters) = 0;
    // The laser pointer acts as a mouse whose positions go from 0, 0 to these
    virtual void set_mouse_input(Handle overlay, float width, float height) = 0;
    // CV_8UC4 in RGBA order. Copied before it returns
    virtual void set_image(Handle overlay, const cv::Mat& rgba) = 0;
    virtual void set_image_file(Handle overlay, const paths::fs::path& file) = 0;
    // Fixed to the headset, in metres
    virtual void set_head_transform(Handle overlay, const Matrix34& head_from_overlay) = 0;
    virtual void set_visible(Handle overlay, bool visible) = 0;
    virtual bool poll_event(Handle overlay, OpenVrEvent& event) = 0;
};

// A background session (VRApplication_Background: it never starts SteamVR). Destroying it shuts OpenVR down.
// OpenVR is process-wide: only one session at a time, used by one thread at a time. Calls take well under a millisecond
class OpenVrSession {
public:
    virtual ~OpenVrSession() = default;

    // ---- IVRSystem
    virtual bool poll_event(OpenVrEvent& event) = 0;
    virtual void acknowledge_quit() = 0;  // SteamVR then doesn't wait for this process
    // left, right, lower edge ("top"), upper edge, as tangents
    virtual std::array<float, 4> projection_raw(::vr::EVREye eye) = 0;
    virtual bool hmd_connected() = 0;
    // Properties of the headset. Throw OpenVrError on a property error ("TrackedProp_UnknownProperty")
    virtual std::string hmd_string(::vr::ETrackedDeviceProperty property) = 0;
    // The value and the error, which is not thrown
    virtual std::pair<bool, ::vr::ETrackedPropertyError> hmd_bool(::vr::ETrackedDeviceProperty property) = 0;
    virtual std::string property_error_name(::vr::ETrackedPropertyError error) = 0;  // "TrackedProp_Success"
    virtual std::string runtime_version() = 0;

    // ---- IVRApplications. These throw OpenVrApplicationError
    virtual void identify_application(int pid, const std::string& app_key) = 0;
    virtual bool is_application_installed(const std::string& app_key) = 0;
    virtual std::string application_string(const std::string& app_key, ::vr::EVRApplicationProperty property) = 0;
    virtual void add_application_manifest(const paths::fs::path& manifest) = 0;
    virtual void remove_application_manifest(const paths::fs::path& manifest) = 0;
    virtual void set_application_auto_launch(const std::string& app_key, bool auto_launch) = 0;
    virtual int scene_process_id() = 0;                        // 0: none
    virtual std::string application_key_of(int pid) = 0;       // "" when SteamVR knows none. Never throws

    // Made at the first call and valid as long as the session. Throws OpenVrInitError without the interface
    virtual OpenVrOverlays& overlays() = 0;
};

using OpenVrOpener = std::function<std::unique_ptr<OpenVrSession>()>;  // open_openvr() or a test's fake

// Loads the library if needed (it stays loaded) and opens a session with IVRSystem and IVRApplications; nothing stays
// open on failure. Blocks for about 0.1 s while SteamVR is closed. Throws OpenVrLibraryMissing or OpenVrInitError, always
// OpenVrLibraryMissing on macOS
std::unique_ptr<OpenVrSession> open_openvr();

// Where the library is looked for, in this order: paths::overlay_dir() (platform/bundle_paths.hpp), then the "runtime" folders
// of openvrpaths.vrpath. Need not exist
std::vector<paths::fs::path> openvr_library_paths();

}  // namespace etvr
