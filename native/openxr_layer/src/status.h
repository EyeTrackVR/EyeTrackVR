// Per-app status reports from the layer to EyeTrackVR: which OpenXR apps run, on which runtime
// and graphics API, whether the layer serves gaze to them, and who reads it (the game itself or
// Quad-Views-Foveated). EyeTrackVR shows this and picks the foveation method from it
// (eyetrackapp/ovr/xr_apps.py reads it).
//
// One small JSON file per instance, "<pid>-<n>.json", in:
//   Windows: %LOCALAPPDATA%\EyeTrackVR\openxr_apps
//   Linux:   /dev/shm/eyetrackvr_openxr_apps_<uid>   (shared with Steam's container, like the gaze block)
//   ETVR_XR_STATUS_DIR overrides both (tests).
// Files are written by a background thread, never on the caller's thread, at most a few times a
// second, and removed when the instance is destroyed. A crashed app leaves its file behind; the
// reader checks that the process is still alive. ETVR_GAZE_LAYER_NO_STATUS=1 turns it all off.

#pragma once

#include <cstdint>
#include <string>

namespace etvr_status {

    struct AppReport {
        std::string exe;     // this process's executable
        std::string app;     // XrApplicationInfo
        std::string engine;
        std::string runtime; // XrInstanceProperties::runtimeName
        std::string system;  // XrSystemProperties::systemName, once the app asked
        std::string graphics; // d3d11, d3d12, vulkan, opengl, headless, or ""
        bool eyeGazeEnabled = false;     // XR_EXT_eye_gaze_interaction enabled by the layer above (app or QVF)
        bool quadViewsRequested = false; // XR_VARJO_quad_views reached this layer (no QVF above it)
        std::string gazeSource;          // "etvr" (this layer), "runtime", or "none" (not served)
        bool gazePublished = false;      // EyeTrackVR's gaze block was there at the last update
        int supportsReported = -1;       // supportsEyeGazeInteraction last answered: 0/1, -1 not asked
        bool qvf = false;                // Quad-Views-Foveated created its eye tracker action set
        uint64_t qvfGazeReads = 0;       // gaze located for QVF's action
        uint64_t appGazeReads = 0;       // gaze located for any other action
        int64_t lastGazeUnixMs = 0;      // last successful gaze location
    };

    // An instance was created / destroyed. The writer thread runs while any instance lives.
    void acquire();
    void release();

    // Queue the report under `key` (a file name without extension), or its removal.
    void post(const std::string& key, const AppReport& report);
    void remove(const std::string& key);

    // "<pid>-<n>", unique within this process.
    std::string newKey();
    std::string currentExePath();
    int64_t unixMs();
    std::string toJson(const AppReport& report, int64_t updatedUnixMs);

} // namespace etvr_status
