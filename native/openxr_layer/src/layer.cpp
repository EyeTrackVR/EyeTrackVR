// XR_APILAYER_EYETRACKVR_eye_gaze: adds XR_EXT_eye_gaze_interaction to OpenXR runtimes that
// don't have it (Monado, WiVRn, Virtual Desktop's VDXR, WMR, ...), fed by EyeTrackVR's gaze
// shared memory (native/sdk/eyetrackvr_gaze.h). Portable: no graphics API, no hooking library.
//
// It stays out of the way unless the app enables XR_EXT_eye_gaze_interaction and the runtime
// below doesn't already have working eye gaze. Then it:
//   - answers supportsEyeGazeInteraction itself,
//   - locates gaze pose action spaces as  head (VIEW) pose * gaze rotation * poseInActionSpace.
// Two cases:
//   - Runtime without the extension (Monado, WiVRn, ...): the layer hides the extension from the
//     runtime and takes the /interaction_profiles/ext/eye_gaze_interaction bindings and the
//     /user/eyes_ext subaction path, which the runtime would reject.
//   - Runtime that lists the extension but reports supportsEyeGazeInteraction = false (VDXR on a
//     headset without eye tracking, SteamVR without a gaze driver) or fakes it (WMR): the runtime
//     keeps the extension and the bindings; the layer overrides the gaze results.
//
// It also adds the extension to xrEnumerateInstanceExtensionProperties as layers above it see it,
// so a layer such as Quad-Views-Foveated, which probes the chain below itself, enables it.
//
// One instance at a time is served; a second concurrent instance is passed straight through.

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <unknwn.h>
#define XR_USE_PLATFORM_WIN32
#else
#include <time.h>
#define XR_USE_TIMESPEC
#endif

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_platform.h>

#include "gaze_source.h"
#include "status.h"

#if defined(_WIN32)
#define LAYER_EXPORT extern "C" __declspec(dllexport)
#else
#define LAYER_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

    constexpr const char* kLayerName = "XR_APILAYER_EYETRACKVR_eye_gaze";
    constexpr const char* kProfile = "/interaction_profiles/ext/eye_gaze_interaction";
    constexpr const char* kUserPath = "/user/eyes_ext";
    constexpr const char* kGazePose = "/user/eyes_ext/input/gaze_ext/pose";
    constexpr const char* kGazeComponent = "/user/eyes_ext/input/gaze_ext"; // accepted for leniency
#ifdef _WIN32
    constexpr const char* kTimeExtension = XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME;
#else
    constexpr const char* kTimeExtension = XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME;
#endif

    void Log(const char* fmt, ...) {
        static const bool quiet = std::getenv("ETVR_GAZE_LAYER_QUIET") != nullptr;
        if (quiet)
            return;
        char buffer[512];
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(buffer, sizeof(buffer), fmt, args);
        va_end(args);
        std::fprintf(stderr, "[%s] %s\n", kLayerName, buffer);
#ifdef _WIN32
        OutputDebugStringA(buffer);
#endif
    }

    // ------------------------------------------------------------------ math

    XrQuaternionf mul(const XrQuaternionf& a, const XrQuaternionf& b) {
        return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    }
    XrQuaternionf conj(const XrQuaternionf& q) {
        return {-q.x, -q.y, -q.z, q.w};
    }
    XrVector3f rotate(const XrQuaternionf& q, const XrVector3f& v) {
        const XrQuaternionf p = mul(mul(q, {v.x, v.y, v.z, 0.f}), conj(q));
        return {p.x, p.y, p.z};
    }
    XrPosef compose(const XrPosef& a, const XrPosef& b) { // a * b: b expressed in a
        const XrVector3f t = rotate(a.orientation, b.position);
        return {mul(a.orientation, b.orientation), {a.position.x + t.x, a.position.y + t.y, a.position.z + t.z}};
    }
    XrPosef invert(const XrPosef& p) {
        const XrQuaternionf q = conj(p.orientation);
        const XrVector3f t = rotate(q, p.position);
        return {q, {-t.x, -t.y, -t.z}};
    }
    // Rotation taking OpenXR forward (-Z) onto unit direction d.
    XrQuaternionf lookRotation(const float d[3]) {
        // a = (0,0,-1); axis = a x d = (d.y, -d.x, 0); w = 1 + a.d = 1 - d.z
        const float w = 1.f - d[2];
        if (w < 1e-6f)
            return {0.f, 1.f, 0.f, 0.f}; // looking straight back: 180 deg about Y
        const float x = d[1], y = -d[0];
        const float n = std::sqrt(x * x + y * y + w * w);
        return {x / n, y / n, 0.f, w / n};
    }
    constexpr XrPosef kIdentity{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};

    // ------------------------------------------------------------------ state

    struct Next {
        PFN_xrGetInstanceProcAddr GetInstanceProcAddr{};
        PFN_xrDestroyInstance DestroyInstance{};
        PFN_xrGetSystemProperties GetSystemProperties{};
        PFN_xrStringToPath StringToPath{};
        PFN_xrPathToString PathToString{};
        PFN_xrCreateAction CreateAction{};
        PFN_xrDestroyAction DestroyAction{};
        PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings{};
        PFN_xrCreateSession CreateSession{};
        PFN_xrDestroySession DestroySession{};
        PFN_xrCreateReferenceSpace CreateReferenceSpace{};
        PFN_xrCreateActionSpace CreateActionSpace{};
        PFN_xrDestroySpace DestroySpace{};
        PFN_xrLocateSpace LocateSpace{};
        PFN_xrLocateSpaces LocateSpaces{};       // OpenXR 1.1, may be absent
        PFN_xrLocateSpacesKHR LocateSpacesKHR{}; // XR_KHR_locate_spaces, may be absent
        PFN_xrGetActionStatePose GetActionStatePose{};
        PFN_xrGetCurrentInteractionProfile GetCurrentInteractionProfile{};
        PFN_xrEnumerateBoundSourcesForAction EnumerateBoundSourcesForAction{};
        PFN_xrGetInputSourceLocalizedName GetInputSourceLocalizedName{};
        PFN_xrCreateActionSet CreateActionSet{};
#ifdef _WIN32
        PFN_xrConvertWin32PerformanceCounterToTimeKHR ConvertTime{};
#else
        PFN_xrConvertTimespecTimeToTimeKHR ConvertTime{};
#endif
    };

    struct GazeSpace {
        XrSession session;
        XrPosef poseInActionSpace;
    };

    struct InstanceState {
        XrInstance instance{XR_NULL_HANDLE};
        Next next;
        // The runtime lists the extension, so it keeps it enabled and accepts its paths.
        bool runtimeHasExtension{false};
        // The runtime's own eye gaze works (it said so in xrGetSystemProperties); the layer then
        // passes gaze through. Only possible when runtimeHasExtension.
        bool runtimeGaze{false};
        bool runtimeGazeKnown{false};
        bool force{false};
        XrPath profile{}, userPath{}, gazePose{}, gazeComponent{};
        std::unordered_set<XrAction> gazeActions;            // bound through the eye gaze profile
        std::unordered_set<XrAction> eyesSubactionActions;   // created with /user/eyes_ext
        std::unordered_map<XrSpace, std::pair<XrAction, XrPosef>> actionSpaces;
        std::unordered_map<XrSession, XrSpace> viewSpaces;
        std::unordered_map<XrSpace, XrSession> spaceSessions;
        etvr::GazeSource gaze;
#ifdef _WIN32
        int64_t qpcFrequency{1};
#endif
        // Status report (status.h). Quad-Views-Foveated is recognised by its action set's name.
        std::string statusKey;
        etvr_status::AppReport report;
        int64_t lastStatusMs{0};
        XrActionSet qvfActionSet{XR_NULL_HANDLE};
        std::unordered_set<XrAction> qvfActions;
    };

    constexpr const char* kQvfActionSetName = "quad_views_foveated_eye_tracker";
    constexpr int64_t kStatusIntervalMs = 1000; // gaze read counters, at most this often

    std::mutex g_mutex;
    InstanceState* g_state = nullptr; // the one served instance
    bool g_serving = false;

    struct Passthrough {
        PFN_xrGetInstanceProcAddr gipa{};
        PFN_xrDestroyInstance destroy{};
        std::string statusKey;
    };
    std::unordered_map<XrInstance, Passthrough> g_passthrough;
    std::unordered_map<XrInstance, PFN_xrGetInstanceProcAddr> g_upper;

    template <typename T>
    void load(PFN_xrGetInstanceProcAddr gipa, XrInstance instance, const char* name, T& fn) {
        PFN_xrVoidFunction f = nullptr;
        if (XR_SUCCEEDED(gipa(instance, name, &f)))
            fn = reinterpret_cast<T>(f);
    }

    // Whether the layer answers gaze queries (false: the runtime's own eye gaze is used).
    bool overriding(const InstanceState& s) {
        return s.force || !s.runtimeGaze;
    }

    bool isGazeAction(InstanceState& s, XrAction action) {
        return overriding(s) && s.gazeActions.count(action) != 0;
    }

    // Queue this instance's status report (no I/O here: status.h's thread writes it).
    void postStatus(InstanceState& s) {
        if (s.statusKey.empty())
            return;
        s.report.gazeSource = overriding(s) ? "etvr" : "runtime";
        s.report.gazePublished = s.gaze.published();
        s.lastStatusMs = etvr_status::unixMs();
        etvr_status::post(s.statusKey, s.report);
    }

    // Asks a runtime that lists the extension whether its eye gaze actually works. Called from
    // xrGetSystemProperties and, for apps that skip that, xrCreateSession.
    void learnRuntimeGaze(InstanceState& s, bool supported, const char* systemName) {
        if (!s.runtimeHasExtension || s.runtimeGazeKnown)
            return;
        // WMR lists the extension and reports support, but there is no eye tracker behind it on PC.
        const bool wmr = systemName && std::strstr(systemName, "Windows Mixed Reality");
        s.runtimeGaze = supported && !wmr;
        s.runtimeGazeKnown = true;
        if (systemName)
            s.report.system = systemName;
        postStatus(s);
        Log("runtime eye gaze %s", !s.runtimeGaze ? "unavailable; serving EyeTrackVR gaze"
                                   : s.force      ? "works, but ETVR_GAZE_LAYER_FORCE is set; serving EyeTrackVR gaze"
                                                  : "works; passing it through");
    }

    struct SpaceInfo {
        bool gaze{false};
        bool qvf{false};
        XrPosef poseInActionSpace{kIdentity};
    };

    SpaceInfo spaceInfo(InstanceState& s, XrSpace space) {
        SpaceInfo info;
        auto it = s.actionSpaces.find(space);
        if (it != s.actionSpaces.end() && isGazeAction(s, it->second.first)) {
            info.gaze = true;
            info.qvf = s.qvfActions.count(it->second.first) != 0;
            info.poseInActionSpace = it->second.second;
        }
        return info;
    }

    bool involvesGaze(InstanceState& s, XrSpace space) {
        auto it = s.actionSpaces.find(space);
        return it != s.actionSpaces.end() && isGazeAction(s, it->second.first);
    }

    XrSession sessionOf(InstanceState& s, XrSpace space) {
        auto it = s.spaceSessions.find(space);
        return it == s.spaceSessions.end() ? XR_NULL_HANDLE : it->second;
    }

    struct GazeLocator {
        InstanceState* state{nullptr};
        XrInstance instance{XR_NULL_HANDLE};
        PFN_xrLocateSpace locate{};
        decltype(Next::ConvertTime) convertTime{};
#ifdef _WIN32
        int64_t qpcFrequency{1};
#endif
        XrSpace view{XR_NULL_HANDLE};
        bool haveGaze{false};
        etvr_gaze gaze{};
        XrTime sampleTime{0};
    };

    struct GazeReads {
        uint64_t app{0};
        uint64_t qvf{0};
    };

    constexpr XrSpaceLocationFlags kLocated = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                                              XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT |
                                              XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;

    GazeLocator snapshotLocator(InstanceState& s, XrSession session) {
        GazeLocator g;
        g.state = &s;
        g.instance = s.instance;
        g.locate = s.next.LocateSpace;
        g.convertTime = s.next.ConvertTime;
#ifdef _WIN32
        g.qpcFrequency = s.qpcFrequency;
#endif
        auto view = s.viewSpaces.find(session);
        if (view != s.viewSpaces.end()) {
            g.view = view->second;
            g.haveGaze = s.gaze.read(g.gaze);
        }
        return g;
    }

    // EyeTrackVR's camera capture time as an XrTime, or 0 if the runtime can't convert times.
    XrTime sampleXrTime(const GazeLocator& g, int64_t sampleTimeNs) {
        XrTime time = 0;
        if (!g.convertTime)
            return 0;
#ifdef _WIN32
        LARGE_INTEGER counter;
        counter.QuadPart = (sampleTimeNs / 1'000'000'000LL) * g.qpcFrequency +
                           (sampleTimeNs % 1'000'000'000LL) * g.qpcFrequency / 1'000'000'000LL;
        if (XR_FAILED(g.convertTime(g.instance, &counter, &time)))
            return 0;
#else
        const timespec ts{time_t(sampleTimeNs / 1'000'000'000LL), long(sampleTimeNs % 1'000'000'000LL)};
        if (XR_FAILED(g.convertTime(g.instance, &ts, &time)))
            return 0;
#endif
        return time;
    }

    void convertSampleTime(GazeLocator& g) {
        if (g.haveGaze)
            g.sampleTime = sampleXrTime(g, g.gaze.sample_time_ns);
    }

    // Location of `space` relative to the session's VIEW space. Gaze spaces are computed (the
    // gaze ray starts between the eyes, the VIEW origin); anything else asks the runtime.
    // Returns the location flags (0 = not locatable).
    XrSpaceLocationFlags locateInView(const GazeLocator& g, XrSpace space, const SpaceInfo& info, XrTime time,
                                      XrPosef& out) {
        if (info.gaze) {
            if (!g.haveGaze)
                return 0;
            const XrPosef gazePose{lookRotation(g.gaze.eyes[ETVR_GAZE_EYE_COMBINED].direction), {0.f, 0.f, 0.f}};
            out = compose(gazePose, info.poseInActionSpace);
            return kLocated;
        }
        if (space == g.view) {
            out = kIdentity;
            return kLocated;
        }
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(g.locate(space, g.view, time, &loc)))
            return 0;
        out = loc.pose;
        return loc.locationFlags;
    }

    // Shared by xrLocateSpace and xrLocateSpaces when a gaze space is involved.
    void locateWithGaze(const GazeLocator& g, XrSpace space, const SpaceInfo& spaceGaze, XrSpace base,
                        const SpaceInfo& baseGaze, XrTime time, XrSpaceLocation* location, GazeReads& reads) {
        XrPosef spaceInView, baseInView;
        const XrSpaceLocationFlags a = locateInView(g, space, spaceGaze, time, spaceInView);
        const XrSpaceLocationFlags b = locateInView(g, base, baseGaze, time, baseInView);
        location->locationFlags = 0;
        location->pose = kIdentity;
        if ((a & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) && (b & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            location->pose = compose(invert(baseInView), spaceInView);
            location->locationFlags = a & b;
            ((spaceGaze.gaze ? spaceGaze.qvf : baseGaze.qvf) ? reads.qvf : reads.app)++;
        }
        for (auto* p = static_cast<XrBaseOutStructure*>(location->next); p; p = p->next) {
            if (p->type == XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT)
                reinterpret_cast<XrEyeGazeSampleTimeEXT*>(p)->time =
                    location->locationFlags ? (g.sampleTime ? g.sampleTime : time) : 0;
            else if (p->type == XR_TYPE_SPACE_VELOCITY)
                reinterpret_cast<XrSpaceVelocity*>(p)->velocityFlags = 0; // not provided for gaze
        }
    }

    void recordGazeReads(const GazeLocator& g, const GazeReads& reads) {
        if (!reads.app && !reads.qvf)
            return;
        std::lock_guard lock(g_mutex);
        if (!g_state || g_state != g.state || g_state->instance != g.instance)
            return;
        InstanceState& s = *g_state;
        const bool first = !s.report.qvfGazeReads && !s.report.appGazeReads;
        s.report.qvfGazeReads += reads.qvf;
        s.report.appGazeReads += reads.app;
        s.report.lastGazeUnixMs = etvr_status::unixMs();
        if (first || s.report.lastGazeUnixMs - s.lastStatusMs >= kStatusIntervalMs)
            postStatus(s);
    }

    // ------------------------------------------------------------------ hooks

#define STATE_OR(fallback)                                                                                         \
    std::lock_guard lock(g_mutex);                                                                                 \
    if (!g_state)                                                                                                  \
        return fallback;                                                                                           \
    InstanceState& s = *g_state

    XrResult XRAPI_CALL hook_xrDestroyInstance(XrInstance instance) {
        PFN_xrDestroyInstance destroy;
        {
            std::lock_guard lock(g_mutex);
            g_upper.erase(instance);
            if (!g_state || g_state->instance != instance)
                return XR_ERROR_HANDLE_INVALID;
            destroy = g_state->next.DestroyInstance;
            etvr_status::remove(g_state->statusKey);
            delete g_state;
            g_state = nullptr;
            g_serving = false;
        }
        etvr_status::release(); // outside the lock: it may wait for the writer thread
        Log("instance destroyed");
        return destroy(instance);
    }

    XrResult XRAPI_CALL passthrough_xrDestroyInstance(XrInstance instance) {
        Passthrough p;
        {
            std::lock_guard lock(g_mutex);
            g_upper.erase(instance);
            auto it = g_passthrough.find(instance);
            if (it == g_passthrough.end())
                return XR_ERROR_HANDLE_INVALID;
            p = it->second;
            g_passthrough.erase(it);
            etvr_status::remove(p.statusKey);
        }
        etvr_status::release();
        return p.destroy ? p.destroy(instance) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }

    XrResult XRAPI_CALL hook_xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* info, XrActionSet* set) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        const XrResult result = s.next.CreateActionSet(instance, info, set);
        if (XR_SUCCEEDED(result) && info && !std::strncmp(info->actionSetName, kQvfActionSetName, XR_MAX_ACTION_SET_NAME_SIZE)) {
            // Quad-Views-Foveated only creates it when the game asked for quad views and eye
            // gaze is supported: it is about to read gaze for its foveated inset.
            s.qvfActionSet = *set;
            s.report.qvf = true;
            Log("Quad-Views-Foveated is using eye gaze");
            postStatus(s);
        }
        return result;
    }

    XrResult XRAPI_CALL hook_xrGetSystemProperties(XrInstance instance, XrSystemId system, XrSystemProperties* props) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (!props)
            return XR_ERROR_VALIDATION_FAILURE;
        if (s.runtimeHasExtension) {
            const XrResult result = s.next.GetSystemProperties(instance, system, props);
            if (XR_FAILED(result))
                return result;
            for (auto* p = reinterpret_cast<XrBaseOutStructure*>(props->next); p; p = p->next) {
                if (p->type != XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT)
                    continue;
                auto* eye = reinterpret_cast<XrSystemEyeGazeInteractionPropertiesEXT*>(p);
                learnRuntimeGaze(s, eye->supportsEyeGazeInteraction == XR_TRUE, props->systemName);
                if (overriding(s)) {
                    eye->supportsEyeGazeInteraction = s.gaze.published() ? XR_TRUE : XR_FALSE;
                    Log("supportsEyeGazeInteraction = %d", int(eye->supportsEyeGazeInteraction));
                }
                s.report.supportsReported = eye->supportsEyeGazeInteraction == XR_TRUE;
                postStatus(s);
            }
            return result;
        }
        // Take our struct out of the chain: the runtime doesn't know the extension.
        XrSystemEyeGazeInteractionPropertiesEXT* eye = nullptr;
        XrBaseOutStructure* before = nullptr;
        for (auto* p = reinterpret_cast<XrBaseOutStructure*>(props); p && p->next; p = p->next) {
            if (p->next->type == XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT) {
                before = p;
                eye = reinterpret_cast<XrSystemEyeGazeInteractionPropertiesEXT*>(p->next);
                p->next = p->next->next;
                break;
            }
        }
        const XrResult result = s.next.GetSystemProperties(instance, system, props);
        if (XR_SUCCEEDED(result) && s.report.system.empty()) {
            s.report.system.assign(props->systemName, strnlen(props->systemName, XR_MAX_SYSTEM_NAME_SIZE));
            postStatus(s);
        }
        if (eye) {
            before->next = reinterpret_cast<XrBaseOutStructure*>(eye);
            // Only while EyeTrackVR publishes gaze, so apps without it keep their usual path.
            eye->supportsEyeGazeInteraction = s.gaze.published() ? XR_TRUE : XR_FALSE;
            Log("supportsEyeGazeInteraction = %d", int(eye->supportsEyeGazeInteraction));
            s.report.supportsReported = eye->supportsEyeGazeInteraction == XR_TRUE;
            postStatus(s);
        }
        return result;
    }

    XrResult createAction(InstanceState& s, XrActionSet set, const XrActionCreateInfo* info, XrAction* action);

    XrResult XRAPI_CALL hook_xrCreateAction(XrActionSet set, const XrActionCreateInfo* info, XrAction* action) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        const XrResult result = createAction(s, set, info, action);
        if (XR_SUCCEEDED(result) && set != XR_NULL_HANDLE && set == s.qvfActionSet)
            s.qvfActions.insert(*action);
        return result;
    }

    XrResult createAction(InstanceState& s, XrActionSet set, const XrActionCreateInfo* info, XrAction* action) {
        if (!info || !info->subactionPaths || s.runtimeHasExtension)
            return s.next.CreateAction(set, info, action);
        // The runtime would reject /user/eyes_ext as a top level path.
        std::vector<XrPath> kept;
        bool hadEyes = false;
        for (uint32_t i = 0; i < info->countSubactionPaths; i++) {
            if (info->subactionPaths[i] == s.userPath)
                hadEyes = true;
            else
                kept.push_back(info->subactionPaths[i]);
        }
        if (!hadEyes)
            return s.next.CreateAction(set, info, action);
        XrActionCreateInfo copy = *info;
        copy.countSubactionPaths = uint32_t(kept.size());
        copy.subactionPaths = kept.empty() ? nullptr : kept.data();
        const XrResult result = s.next.CreateAction(set, &copy, action);
        if (XR_SUCCEEDED(result))
            s.eyesSubactionActions.insert(*action);
        return result;
    }

    XrResult XRAPI_CALL hook_xrDestroyAction(XrAction action) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        s.gazeActions.erase(action);
        s.eyesSubactionActions.erase(action);
        s.qvfActions.erase(action);
        return s.next.DestroyAction(action);
    }

    XrResult XRAPI_CALL hook_xrSuggestInteractionProfileBindings(XrInstance instance,
                                                                 const XrInteractionProfileSuggestedBinding* suggested) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (!suggested || suggested->interactionProfile != s.profile)
            return s.next.SuggestInteractionProfileBindings(instance, suggested);
        std::unordered_set<XrAction> actions;
        for (uint32_t i = 0; i < suggested->countSuggestedBindings; i++) {
            const XrActionSuggestedBinding& b = suggested->suggestedBindings[i];
            if (b.binding != s.gazePose && b.binding != s.gazeComponent && !s.runtimeHasExtension)
                return XR_ERROR_PATH_UNSUPPORTED;
            actions.insert(b.action);
        }
        if (s.runtimeHasExtension) {
            // The runtime validates and keeps them too (its own gaze, if it has any, needs them).
            const XrResult result = s.next.SuggestInteractionProfileBindings(instance, suggested);
            if (XR_FAILED(result))
                return result;
        }
        // A later suggestion for the same profile replaces the earlier one.
        s.gazeActions = std::move(actions);
        Log("eye gaze bindings: %zu action(s)", s.gazeActions.size());
        return XR_SUCCESS;
    }

    XrResult XRAPI_CALL hook_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
        PFN_xrCreateSession createSession;
        PFN_xrCreateReferenceSpace createReferenceSpace;
        PFN_xrGetSystemProperties getSystemProperties = nullptr;
        {
            std::lock_guard lock(g_mutex);
            if (!g_state)
                return XR_ERROR_HANDLE_INVALID;
            const InstanceState& s = *g_state;
            createSession = s.next.CreateSession;
            createReferenceSpace = s.next.CreateReferenceSpace;
            if (s.runtimeHasExtension && !s.runtimeGazeKnown)
                getSystemProperties = s.next.GetSystemProperties;
        }
        const XrResult result = createSession(instance, info, session);
        if (XR_FAILED(result) || !info || !session)
            return result;
        XrSystemEyeGazeInteractionPropertiesEXT eye{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES, &eye};
        const bool probed = getSystemProperties && XR_SUCCEEDED(getSystemProperties(instance, info->systemId, &props));
        XrReferenceSpaceCreateInfo view{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        view.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        view.poseInReferenceSpace = kIdentity;
        XrSpace space = XR_NULL_HANDLE;
        const bool viewCreated = XR_SUCCEEDED(createReferenceSpace(*session, &view, &space));
        {
            std::lock_guard lock(g_mutex);
            if (g_state && g_state->instance == instance) {
                InstanceState& s = *g_state;
                if (probed)
                    learnRuntimeGaze(s, eye.supportsEyeGazeInteraction == XR_TRUE, props.systemName);
                if (viewCreated) {
                    s.viewSpaces[*session] = space;
                    s.spaceSessions[space] = *session;
                }
            }
        }
        if (!viewCreated)
            Log("could not create a VIEW space; gaze unavailable for this session");
        return result;
    }

    XrResult XRAPI_CALL hook_xrDestroySession(XrSession session) {
        PFN_xrDestroySpace destroySpace;
        PFN_xrDestroySession destroySession;
        XrSpace viewSpace = XR_NULL_HANDLE;
        {
            std::lock_guard lock(g_mutex);
            if (!g_state)
                return XR_ERROR_HANDLE_INVALID;
            InstanceState& s = *g_state;
            destroySpace = s.next.DestroySpace;
            destroySession = s.next.DestroySession;
            auto view = s.viewSpaces.find(session);
            if (view != s.viewSpaces.end()) {
                viewSpace = view->second;
                s.viewSpaces.erase(view);
            }
            for (auto it = s.spaceSessions.begin(); it != s.spaceSessions.end();) {
                if (it->second == session) {
                    s.actionSpaces.erase(it->first);
                    it = s.spaceSessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (viewSpace != XR_NULL_HANDLE)
            destroySpace(viewSpace);
        return destroySession(session);
    }

    XrResult XRAPI_CALL hook_xrCreateReferenceSpace(XrSession session, const XrReferenceSpaceCreateInfo* info, XrSpace* space) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        const XrResult result = s.next.CreateReferenceSpace(session, info, space);
        if (XR_SUCCEEDED(result))
            s.spaceSessions[*space] = session;
        return result;
    }

    XrResult XRAPI_CALL hook_xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo* info, XrSpace* space) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (!info)
            return s.next.CreateActionSpace(session, info, space);
        XrActionSpaceCreateInfo copy = *info;
        if (copy.subactionPath == s.userPath && !s.runtimeHasExtension)
            copy.subactionPath = XR_NULL_PATH; // stripped at xrCreateAction too
        const XrResult result = s.next.CreateActionSpace(session, &copy, space);
        if (XR_SUCCEEDED(result)) {
            // Bindings may be suggested after the space exists, so remember every action space.
            s.actionSpaces[*space] = {info->action, info->poseInActionSpace};
            s.spaceSessions[*space] = session;
        }
        return result;
    }

    XrResult XRAPI_CALL hook_xrDestroySpace(XrSpace space) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        s.actionSpaces.erase(space);
        s.spaceSessions.erase(space);
        return s.next.DestroySpace(space);
    }

    XrResult XRAPI_CALL hook_xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation* location) {
        PFN_xrLocateSpace locate;
        SpaceInfo spaceGaze, baseGaze;
        GazeLocator g;
        {
            std::lock_guard lock(g_mutex);
            if (!g_state)
                return XR_ERROR_HANDLE_INVALID;
            InstanceState& s = *g_state;
            locate = s.next.LocateSpace;
            if (location) {
                spaceGaze = spaceInfo(s, space);
                baseGaze = spaceInfo(s, base);
                if (spaceGaze.gaze || baseGaze.gaze)
                    g = snapshotLocator(s, sessionOf(s, spaceGaze.gaze ? space : base));
            }
        }
        if (!spaceGaze.gaze && !baseGaze.gaze)
            return locate(space, base, time, location);
        if (g.view == XR_NULL_HANDLE)
            return XR_ERROR_HANDLE_INVALID;
        convertSampleTime(g);
        GazeReads reads;
        locateWithGaze(g, space, spaceGaze, base, baseGaze, time, location, reads);
        recordGazeReads(g, reads);
        return XR_SUCCESS;
    }

    // xrLocateSpaces (1.1) and xrLocateSpacesKHR share a signature; `which` picks the runtime's.
    XrResult locateMany(XrSession session, const XrSpacesLocateInfo* info, XrSpaceLocations* out,
                        PFN_xrLocateSpaces Next::*which) {
        PFN_xrLocateSpaces forward;
        SpaceInfo baseGaze;
        std::vector<SpaceInfo> spaceGaze;
        GazeLocator g;
        bool gaze = false;
        {
            std::lock_guard lock(g_mutex);
            if (!g_state)
                return XR_ERROR_HANDLE_INVALID;
            InstanceState& s = *g_state;
            forward = s.next.*which;
            if (info && out) {
                baseGaze = spaceInfo(s, info->baseSpace);
                gaze = baseGaze.gaze;
                for (uint32_t i = 0; i < info->spaceCount && !gaze; i++)
                    gaze = involvesGaze(s, info->spaces[i]);
                if (gaze) {
                    spaceGaze.reserve(info->spaceCount);
                    for (uint32_t i = 0; i < info->spaceCount; i++)
                        spaceGaze.push_back(spaceInfo(s, info->spaces[i]));
                    g = snapshotLocator(s, session);
                }
            }
        }
        if (!gaze)
            return forward(session, info, out);
        if (out->locationCount != info->spaceCount)
            return XR_ERROR_VALIDATION_FAILURE;
        if (g.view == XR_NULL_HANDLE)
            return XR_ERROR_HANDLE_INVALID;
        convertSampleTime(g);
        XrSpaceVelocities* velocities = nullptr;
        for (auto* p = static_cast<XrBaseOutStructure*>(out->next); p; p = p->next)
            if (p->type == XR_TYPE_SPACE_VELOCITIES)
                velocities = reinterpret_cast<XrSpaceVelocities*>(p);
        GazeReads reads;
        XrResult result = XR_SUCCESS;
        for (uint32_t i = 0; i < info->spaceCount; i++) {
            XrSpaceVelocity velocity{XR_TYPE_SPACE_VELOCITY};
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION, velocities ? &velocity : nullptr};
            if (spaceGaze[i].gaze || baseGaze.gaze)
                locateWithGaze(g, info->spaces[i], spaceGaze[i], info->baseSpace, baseGaze, info->time, &loc, reads);
            else
                result = g.locate(info->spaces[i], info->baseSpace, info->time, &loc);
            if (XR_FAILED(result))
                break;
            out->locations[i] = {loc.locationFlags, loc.pose};
            if (velocities && i < velocities->velocityCount)
                velocities->velocities[i] = {velocity.velocityFlags, velocity.linearVelocity, velocity.angularVelocity};
        }
        recordGazeReads(g, reads);
        return result;
    }

    XrResult XRAPI_CALL hook_xrLocateSpaces(XrSession session, const XrSpacesLocateInfo* info, XrSpaceLocations* out) {
        return locateMany(session, info, out, &Next::LocateSpaces);
    }

    XrResult XRAPI_CALL hook_xrLocateSpacesKHR(XrSession session, const XrSpacesLocateInfo* info, XrSpaceLocations* out) {
        return locateMany(session, info, out, &Next::LocateSpacesKHR);
    }

    XrResult XRAPI_CALL hook_xrGetActionStatePose(XrSession session, const XrActionStateGetInfo* info, XrActionStatePose* state) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (!info || !state)
            return s.next.GetActionStatePose(session, info, state);
        XrActionStateGetInfo copy = *info;
        const bool eyesSubaction = copy.subactionPath == s.userPath;
        if (eyesSubaction && !s.runtimeHasExtension)
            copy.subactionPath = XR_NULL_PATH;
        const XrResult result = s.next.GetActionStatePose(session, &copy, state);
        if (XR_SUCCEEDED(result) && isGazeAction(s, info->action) &&
            (info->subactionPath == XR_NULL_PATH || eyesSubaction)) {
            // Active while EyeTrackVR has gaze; otherwise whatever the runtime said for the
            // action's other bindings (if it has any).
            etvr_gaze gaze;
            if (s.gaze.read(gaze))
                state->isActive = XR_TRUE;
            else if (eyesSubaction)
                state->isActive = XR_FALSE;
        }
        return result;
    }

    XrResult XRAPI_CALL hook_xrGetCurrentInteractionProfile(XrSession session, XrPath topLevelUserPath,
                                                           XrInteractionProfileState* state) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (topLevelUserPath != s.userPath || !state || !overriding(s))
            return s.next.GetCurrentInteractionProfile(session, topLevelUserPath, state);
        state->interactionProfile = s.gazeActions.empty() ? XR_NULL_PATH : s.profile;
        return XR_SUCCESS;
    }

    XrResult XRAPI_CALL hook_xrEnumerateBoundSourcesForAction(XrSession session,
                                                             const XrBoundSourcesForActionEnumerateInfo* info,
                                                             uint32_t capacity, uint32_t* count, XrPath* sources) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (!info || !count || !isGazeAction(s, info->action))
            return s.next.EnumerateBoundSourcesForAction(session, info, capacity, count, sources);
        uint32_t runtimeCount = 0;
        XrResult result = s.next.EnumerateBoundSourcesForAction(session, info, 0, &runtimeCount, nullptr);
        if (XR_FAILED(result))
            return result;
        std::vector<XrPath> all(runtimeCount);
        if (runtimeCount) {
            result = s.next.EnumerateBoundSourcesForAction(session, info, runtimeCount, &runtimeCount, all.data());
            if (XR_FAILED(result))
                return result;
        }
        all.resize(runtimeCount);
        if (std::find(all.begin(), all.end(), s.gazePose) == all.end())
            all.push_back(s.gazePose);
        *count = uint32_t(all.size());
        if (capacity == 0)
            return XR_SUCCESS;
        if (!sources)
            return XR_ERROR_VALIDATION_FAILURE;
        if (capacity < all.size())
            return XR_ERROR_SIZE_INSUFFICIENT;
        std::copy(all.begin(), all.end(), sources);
        return XR_SUCCESS;
    }

    XrResult XRAPI_CALL hook_xrGetInputSourceLocalizedName(XrSession session, const XrInputSourceLocalizedNameGetInfo* info,
                                                          uint32_t capacity, uint32_t* count, char* buffer) {
        STATE_OR(XR_ERROR_HANDLE_INVALID);
        if (!info || !count || info->sourcePath != s.gazePose || !overriding(s))
            return s.next.GetInputSourceLocalizedName(session, info, capacity, count, buffer);
        std::string name;
        if (info->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT)
            name += "Eyes ";
        if (info->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_INTERACTION_PROFILE_BIT)
            name += "EyeTrackVR Eye Tracker ";
        if (info->whichComponents & XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT)
            name += "Gaze ";
        if (!name.empty())
            name.pop_back();
        *count = uint32_t(name.size() + 1);
        if (capacity == 0)
            return XR_SUCCESS;
        if (!buffer)
            return XR_ERROR_VALIDATION_FAILURE;
        if (capacity < *count)
            return XR_ERROR_SIZE_INSUFFICIENT;
        std::memcpy(buffer, name.c_str(), *count);
        return XR_SUCCESS;
    }

    struct Hook {
        const char* name;
        PFN_xrVoidFunction fn;
    };
#define HOOK(f) {#f, reinterpret_cast<PFN_xrVoidFunction>(hook_##f)}
    const Hook kHooks[] = {
        HOOK(xrDestroyInstance),
        HOOK(xrGetSystemProperties),
        HOOK(xrCreateAction),
        HOOK(xrCreateActionSet),
        HOOK(xrDestroyAction),
        HOOK(xrSuggestInteractionProfileBindings),
        HOOK(xrCreateSession),
        HOOK(xrDestroySession),
        HOOK(xrCreateReferenceSpace),
        HOOK(xrCreateActionSpace),
        HOOK(xrDestroySpace),
        HOOK(xrLocateSpace),
        HOOK(xrLocateSpaces),
        HOOK(xrLocateSpacesKHR),
        HOOK(xrGetActionStatePose),
        HOOK(xrGetCurrentInteractionProfile),
        HOOK(xrEnumerateBoundSourcesForAction),
        HOOK(xrGetInputSourceLocalizedName),
    };

    // The next layer's (or runtime's) xrEnumerateInstanceExtensionProperties. The loader answers
    // apps itself, adding the extension from our manifest; this is for layers above us, which
    // ask the chain directly (Quad-Views-Foveated does, through a throwaway instance).
    PFN_xrEnumerateInstanceExtensionProperties g_nextEnumerate = nullptr;

    XrResult XRAPI_CALL layer_xrEnumerateInstanceExtensionProperties(const char* layerName, uint32_t capacity,
                                                                     uint32_t* count, XrExtensionProperties* props) {
        PFN_xrEnumerateInstanceExtensionProperties next;
        {
            std::lock_guard lock(g_mutex);
            next = g_nextEnumerate;
        }
        if (!count)
            return XR_ERROR_VALIDATION_FAILURE;
        const XrExtensionProperties ours{XR_TYPE_EXTENSION_PROPERTIES, nullptr, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, 1};
        std::vector<XrExtensionProperties> all;
        if (layerName && !std::strcmp(layerName, kLayerName)) {
            all.push_back(ours);
        } else {
            if (!next)
                return XR_ERROR_RUNTIME_FAILURE;
            uint32_t n = 0;
            XrResult r = next(layerName, 0, &n, nullptr);
            if (XR_FAILED(r))
                return r;
            all.assign(n, {XR_TYPE_EXTENSION_PROPERTIES});
            if (n && XR_FAILED(r = next(layerName, n, &n, all.data())))
                return r;
            all.resize(n);
            const bool listed = std::any_of(all.begin(), all.end(), [](const XrExtensionProperties& p) {
                return !std::strcmp(p.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            });
            if (!layerName && !listed)
                all.push_back(ours);
        }
        *count = uint32_t(all.size());
        if (capacity == 0)
            return XR_SUCCESS;
        if (!props)
            return XR_ERROR_VALIDATION_FAILURE;
        if (capacity < all.size())
            return XR_ERROR_SIZE_INSUFFICIENT;
        for (size_t i = 0; i < all.size(); i++) {
            props[i].extensionVersion = all[i].extensionVersion;
            std::memcpy(props[i].extensionName, all[i].extensionName, XR_MAX_EXTENSION_NAME_SIZE);
        }
        return XR_SUCCESS;
    }

    XrResult getInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function, bool serving) {
        if (name && function && !std::strcmp(name, "xrEnumerateInstanceExtensionProperties")) {
            std::lock_guard lock(g_mutex);
            if (g_nextEnumerate) {
                *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrEnumerateInstanceExtensionProperties);
                return XR_SUCCESS;
            }
        }
        PFN_xrGetInstanceProcAddr next = nullptr;
        bool served = false;
        bool upper = false;
        {
            std::lock_guard lock(g_mutex);
            const auto up = serving ? g_upper.end() : g_upper.find(instance);
            if (up != g_upper.end()) {
                next = up->second;
                upper = true;
            } else if (g_state && g_state->instance == instance) {
                next = g_state->next.GetInstanceProcAddr;
                served = true;
            } else if (auto it = g_passthrough.find(instance); it != g_passthrough.end()) {
                next = it->second.gipa;
            }
        }
        if (!next)
            return XR_ERROR_HANDLE_INVALID;
        const XrResult result = next(instance, name, function);
        if (XR_FAILED(result) || upper)
            return result;
        if (!served) {
            // Pass-through instances only report that they exist (status.h).
            if (!std::strcmp(name, "xrDestroyInstance"))
                *function = reinterpret_cast<PFN_xrVoidFunction>(passthrough_xrDestroyInstance);
            return result;
        }
        for (const Hook& h : kHooks) {
            if (!std::strcmp(name, h.name)) {
                *function = h.fn;
                break;
            }
        }
        return result;
    }

    XrResult XRAPI_CALL layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
        return getInstanceProcAddr(instance, name, function, false);
    }

    XrResult XRAPI_CALL serving_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
        return getInstanceProcAddr(instance, name, function, true);
    }

    bool runtimeHasExtension(PFN_xrGetInstanceProcAddr gipa, const char* extension) {
        PFN_xrEnumerateInstanceExtensionProperties enumerate = nullptr;
        load(gipa, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", enumerate);
        if (!enumerate)
            return false;
        uint32_t count = 0;
        if (XR_FAILED(enumerate(nullptr, 0, &count, nullptr)))
            return false;
        std::vector<XrExtensionProperties> props(count, {XR_TYPE_EXTENSION_PROPERTIES});
        if (XR_FAILED(enumerate(nullptr, count, &count, props.data())))
            return false;
        return std::any_of(props.begin(), props.begin() + count,
                           [&](const XrExtensionProperties& p) { return !std::strcmp(p.extensionName, extension); });
    }

    // What every status report starts with: the app, its graphics API and the runtime.
    etvr_status::AppReport baseReport(const XrInstanceCreateInfo* info, PFN_xrGetInstanceProcAddr nextGipa,
                                      XrInstance instance) {
        etvr_status::AppReport r;
        r.exe = etvr_status::currentExePath();
        r.app.assign(info->applicationInfo.applicationName,
                     strnlen(info->applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE));
        r.engine.assign(info->applicationInfo.engineName, strnlen(info->applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE));
        static const std::pair<const char*, const char*> kGraphics[] = {
            {"XR_KHR_D3D11_enable", "d3d11"},     {"XR_KHR_D3D12_enable", "d3d12"},
            {"XR_KHR_vulkan_enable2", "vulkan"},  {"XR_KHR_vulkan_enable", "vulkan"},
            {"XR_KHR_opengl_enable", "opengl"},   {"XR_MND_headless", "headless"},
        };
        for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
            const char* e = info->enabledExtensionNames[i];
            for (const auto& [extension, api] : kGraphics)
                if (r.graphics.empty() && !std::strcmp(e, extension))
                    r.graphics = api;
            r.eyeGazeEnabled |= !std::strcmp(e, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            r.quadViewsRequested |= !std::strcmp(e, "XR_VARJO_quad_views");
        }
        PFN_xrGetInstanceProperties properties = nullptr;
        load(nextGipa, instance, "xrGetInstanceProperties", properties);
        XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
        if (properties && XR_SUCCEEDED(properties(instance, &ip)))
            r.runtime.assign(ip.runtimeName, strnlen(ip.runtimeName, XR_MAX_RUNTIME_NAME_SIZE));
        r.gazeSource = "none";
        return r;
    }

    XrResult XRAPI_CALL layer_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info,
                                                       const XrApiLayerCreateInfo* layerInfo,
                                                       XrInstance* instance) {
        if (!info)
            return XR_ERROR_VALIDATION_FAILURE;
        if (!layerInfo || !layerInfo->nextInfo)
            return XR_ERROR_INITIALIZATION_FAILED;
        PFN_xrGetInstanceProcAddr nextGipa = layerInfo->nextInfo->nextGetInstanceProcAddr;

        // Hand the next layer (or the runtime) the rest of the chain.
        XrApiLayerCreateInfo nextLayerInfo = *layerInfo;
        nextLayerInfo.nextInfo = layerInfo->nextInfo->next;

        const XrApiLayerNextInfo* lowest = nullptr;
        for (const XrApiLayerNextInfo* n = layerInfo->nextInfo; n; n = n->next) {
            if (n->nextGetInstanceProcAddr == layer_xrGetInstanceProcAddr)
                lowest = n;
        }
        if (lowest) {
            Log("loaded more than once; the lowest copy serves this instance");
            std::vector<XrApiLayerNextInfo> chain;
            for (const XrApiLayerNextInfo* n = layerInfo->nextInfo; n; n = n->next) {
                if (n == lowest) {
                    chain.push_back(*n);
                    chain.back().nextGetInstanceProcAddr = serving_xrGetInstanceProcAddr;
                } else if (n->nextGetInstanceProcAddr != layer_xrGetInstanceProcAddr) {
                    chain.push_back(*n);
                }
            }
            for (size_t i = 0; i < chain.size(); i++)
                chain[i].next = i + 1 < chain.size() ? &chain[i + 1] : nullptr;
            XrApiLayerCreateInfo chainInfo = *layerInfo;
            chainInfo.nextInfo = chain[0].next;
            const XrResult result = chain[0].nextCreateApiLayerInstance(info, &chainInfo, instance);
            if (XR_SUCCEEDED(result)) {
                std::lock_guard lock(g_mutex);
                g_upper[*instance] = chain[0].nextGetInstanceProcAddr;
            }
            return result;
        }

        {
            PFN_xrEnumerateInstanceExtensionProperties enumerate = nullptr;
            load(nextGipa, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", enumerate);
            std::lock_guard lock(g_mutex);
            if (enumerate)
                g_nextEnumerate = enumerate;
        }

        bool appWantsGaze = false;
        for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
            appWantsGaze |= !std::strcmp(info->enabledExtensionNames[i], XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
        const bool force = std::getenv("ETVR_GAZE_LAYER_FORCE") != nullptr;
        const bool runtimeHasGaze = runtimeHasExtension(nextGipa, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
        // Served even when the runtime lists the extension: whether its gaze works is only known
        // from xrGetSystemProperties (VDXR lists it on every headset).
        bool serve = appWantsGaze;
        {
            std::lock_guard lock(g_mutex);
            if (serve && g_serving) {
                Log("another instance is already served; passing this one through");
                serve = false;
            }
            g_serving |= serve;
        }

        if (!serve) {
            const XrResult result = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &nextLayerInfo, instance);
            if (XR_SUCCEEDED(result)) {
                Passthrough p;
                p.gipa = nextGipa;
                load(nextGipa, *instance, "xrDestroyInstance", p.destroy);
                p.statusKey = etvr_status::newKey();
                const etvr_status::AppReport report = baseReport(info, nextGipa, *instance);
                etvr_status::acquire();
                etvr_status::post(p.statusKey, report);
                std::lock_guard lock(g_mutex);
                g_passthrough[*instance] = std::move(p);
            }
            Log("pass-through (%s)", !appWantsGaze ? "app does not use eye gaze" : "second instance");
            return result;
        }

        // Enabled extensions as the runtime should see them: without eye gaze, with time conversion.
        std::vector<const char*> extensions;
        bool timeEnabled = false;
        for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
            const char* e = info->enabledExtensionNames[i];
            if (!std::strcmp(e, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) && !runtimeHasGaze)
                continue;
            timeEnabled |= !std::strcmp(e, kTimeExtension);
            extensions.push_back(e);
        }
        const bool timeAvailable = timeEnabled || runtimeHasExtension(nextGipa, kTimeExtension);
        if (timeAvailable && !timeEnabled)
            extensions.push_back(kTimeExtension);
        XrInstanceCreateInfo copy = *info;
        copy.enabledExtensionCount = uint32_t(extensions.size());
        copy.enabledExtensionNames = extensions.data();

        const XrResult result = layerInfo->nextInfo->nextCreateApiLayerInstance(&copy, &nextLayerInfo, instance);
        if (XR_FAILED(result)) {
            std::lock_guard lock(g_mutex);
            g_serving = false;
            return result;
        }

        auto* s = new InstanceState;
        s->instance = *instance;
        s->runtimeHasExtension = runtimeHasGaze;
        s->force = force;
        Next& n = s->next;
        n.GetInstanceProcAddr = nextGipa;
        load(nextGipa, *instance, "xrDestroyInstance", n.DestroyInstance);
        load(nextGipa, *instance, "xrGetSystemProperties", n.GetSystemProperties);
        load(nextGipa, *instance, "xrStringToPath", n.StringToPath);
        load(nextGipa, *instance, "xrPathToString", n.PathToString);
        load(nextGipa, *instance, "xrCreateAction", n.CreateAction);
        load(nextGipa, *instance, "xrDestroyAction", n.DestroyAction);
        load(nextGipa, *instance, "xrSuggestInteractionProfileBindings", n.SuggestInteractionProfileBindings);
        load(nextGipa, *instance, "xrCreateSession", n.CreateSession);
        load(nextGipa, *instance, "xrDestroySession", n.DestroySession);
        load(nextGipa, *instance, "xrCreateReferenceSpace", n.CreateReferenceSpace);
        load(nextGipa, *instance, "xrCreateActionSpace", n.CreateActionSpace);
        load(nextGipa, *instance, "xrDestroySpace", n.DestroySpace);
        load(nextGipa, *instance, "xrLocateSpace", n.LocateSpace);
        load(nextGipa, *instance, "xrLocateSpaces", n.LocateSpaces);
        load(nextGipa, *instance, "xrLocateSpacesKHR", n.LocateSpacesKHR);
        load(nextGipa, *instance, "xrGetActionStatePose", n.GetActionStatePose);
        load(nextGipa, *instance, "xrGetCurrentInteractionProfile", n.GetCurrentInteractionProfile);
        load(nextGipa, *instance, "xrEnumerateBoundSourcesForAction", n.EnumerateBoundSourcesForAction);
        load(nextGipa, *instance, "xrGetInputSourceLocalizedName", n.GetInputSourceLocalizedName);
        load(nextGipa, *instance, "xrCreateActionSet", n.CreateActionSet);
        if (timeAvailable) {
#ifdef _WIN32
            load(nextGipa, *instance, "xrConvertWin32PerformanceCounterToTimeKHR", n.ConvertTime);
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            s->qpcFrequency = frequency.QuadPart;
#else
            load(nextGipa, *instance, "xrConvertTimespecTimeToTimeKHR", n.ConvertTime);
#endif
        }
        n.StringToPath(*instance, kProfile, &s->profile);
        n.StringToPath(*instance, kUserPath, &s->userPath);
        n.StringToPath(*instance, kGazePose, &s->gazePose);
        n.StringToPath(*instance, kGazeComponent, &s->gazeComponent);

        s->statusKey = etvr_status::newKey();
        s->report = baseReport(info, nextGipa, *instance);
        s->report.eyeGazeEnabled = true;
        etvr_status::acquire();
        std::lock_guard lock(g_mutex);
        g_state = s;
        postStatus(*s);
        Log("serving XR_EXT_eye_gaze_interaction from EyeTrackVR (runtime %s the extension, gaze %s, sample times %s)",
            runtimeHasGaze ? "lists" : "lacks", s->gaze.published() ? "published" : "not published yet",
            n.ConvertTime ? "converted" : "approximate");
        return result;
    }

} // namespace

LAYER_EXPORT XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo,
                                                                    const char* layerName,
                                                                    XrNegotiateApiLayerRequest* request) {
    if (!loaderInfo || !request || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;
    if (layerName && std::strcmp(layerName, kLayerName) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    // Works with OpenXR 1.0 and 1.1 apps; report the newest the loader accepts.
    request->layerApiVersion = std::min<XrVersion>(loaderInfo->maxApiVersion, XR_API_VERSION_1_1);
    request->getInstanceProcAddr = layer_xrGetInstanceProcAddr;
    request->createApiLayerInstance = layer_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}
