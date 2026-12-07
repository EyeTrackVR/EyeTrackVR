// Android (Quest) entry point of the calibration overlay: what the desktop
// main.cpp does, for a NativeActivity. The app's TrackerService drives it over
// the same loopback UDP protocol the PC app uses (modes.cpp) and reads the
// resolved gaze range from the same log line.
//
// Intent extra "args" (String[]): the desktop command line, e.g.
//   interactive --coverage=0.9 --max-deg=40 --max-deg-up=20 --max-deg-down=40 --lang=en

#include <android/log.h>
#include <android_native_app_glue.h>
#include <jni.h>

#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_PLATFORM_ANDROID
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "config.h"
#include "i18n.h"
#include "modes.h"
#include "net.h"
#include "presenter.h"
#include "session.h"
#include "text.h"
#include "xr_app.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

extern const unsigned char etvr_font[];
extern const unsigned long etvr_font_size;

namespace {

android_app* g_app = nullptr;

// stdout -> logcat and <files>/eyetrackvr_overlay.log, flushed per line.
class LogBuf : public std::streambuf {
public:
    explicit LogBuf(const std::string& path) : file_(path, std::ios::out | std::ios::trunc) {}

protected:
    int overflow(int c) override {
        if (c == EOF) return 0;
        if (c == '\n') {
            __android_log_write(ANDROID_LOG_INFO, "etvr_overlay", line_.c_str());
            if (file_) file_ << line_ << std::endl;
            line_.clear();
        } else {
            line_.push_back((char)c);
        }
        return c;
    }

private:
    std::ofstream file_;
    std::string line_;
};

std::vector<std::string> intent_args(android_app* app, JNIEnv* env) {
    std::vector<std::string> out;
    jobject activity = app->activity->clazz;
    jclass activity_class = env->GetObjectClass(activity);
    jobject intent = env->CallObjectMethod(
        activity, env->GetMethodID(activity_class, "getIntent", "()Landroid/content/Intent;"));
    if (!intent) return out;
    jmethodID get = env->GetMethodID(env->GetObjectClass(intent), "getStringArrayExtra",
                                     "(Ljava/lang/String;)[Ljava/lang/String;");
    jstring key = env->NewStringUTF("args");
    auto array = (jobjectArray)env->CallObjectMethod(intent, get, key);
    if (!array) return out;
    for (jsize i = 0; i < env->GetArrayLength(array); ++i) {
        auto item = (jstring)env->GetObjectArrayElement(array, i);
        const char* chars = env->GetStringUTFChars(item, nullptr);
        out.emplace_back(chars);
        env->ReleaseStringUTFChars(item, chars);
        env->DeleteLocalRef(item);
    }
    return out;
}

bool init_loader(android_app* app) {
    PFN_xrInitializeLoaderKHR init = nullptr;
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction*)&init);
    if (!init) {
        std::cout << "[ERROR] The OpenXR loader has no xrInitializeLoaderKHR\n";
        return false;
    }
    XrLoaderInitInfoAndroidKHR info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    info.applicationVM = app->activity->vm;
    info.applicationContext = app->activity->clazz;
    const XrResult r = init((const XrLoaderInitInfoBaseHeaderKHR*)&info);
    if (XR_FAILED(r)) std::cout << "[ERROR] xrInitializeLoaderKHR failed (XrResult " << (int)r << ")\n";
    return XR_SUCCEEDED(r);
}

// Android lifecycle and input. Returns false once the activity is going away.
bool pump(android_app* app) {
    int events = 0;
    android_poll_source* source = nullptr;
    while (ALooper_pollOnce(0, nullptr, &events, (void**)&source) >= 0) {
        if (source) source->process(app, source);
    }
    return !app->destroyRequested;
}

float flag(const std::string& arg, const char* name, float fallback, float lo, float hi) {
    const std::string prefix = std::string("--") + name + "=";
    if (arg.rfind(prefix, 0) != 0) return fallback;
    char* end = nullptr;
    const float v = std::strtof(arg.c_str() + prefix.size(), &end);
    return (end && *end == '\0' && v > lo && v <= hi) ? v : fallback;
}

int run(android_app* app, const std::vector<std::string>& args, const std::string& files) {
    std::string mode_name = "interactive";
    std::string lang = "en";
    FovConfig fov;
    for (const std::string& arg : args) {
        if (is_mode_name(arg)) mode_name = arg;
        if (arg.rfind("--lang=", 0) == 0) lang = arg.substr(7);
        fov.coverage = flag(arg, "coverage", fov.coverage, 0.0f, 1.0f);
        fov.max_deg = flag(arg, "max-deg", fov.max_deg, 0.0f, 89.9f);
        fov.max_deg_up = flag(arg, "max-deg-up", fov.max_deg_up, 0.0f, 89.9f);
        fov.max_deg_down = flag(arg, "max-deg-down", fov.max_deg_down, 0.0f, 89.9f);
    }
    std::cout << "EyeTrackVR Calibration Overlay " << cfg::VERSION << " — " << mode_name << " (Android)\n";
    std::cout << "[INFO] Language: " << i18n::set_language(lang) << "\n";

    UdpNet net;
    if (!net.init_send(cfg::PORT_SIGNAL)) return 1;
    std::unique_ptr<IMode> mode = make_mode(mode_name);
    if (mode->needs_recv() && !net.init_recv(cfg::PORT_CMD)) return 1;

    const std::string font = files + "/OpenSans-Regular.ttf";
    {
        std::ofstream out(font, std::ios::binary | std::ios::trunc);
        out.write((const char*)etvr_font, (std::streamsize)etvr_font_size);
    }
    std::vector<std::string> fallbacks;
    for (const char* path : {"/system/fonts/NotoSansCJK-Regular.ttc", "/system/fonts/Roboto-Regular.ttf"})
        if (access(path, R_OK) == 0) fallbacks.emplace_back(path);
    TextRenderer text;
    if (!text.load(font, fallbacks)) std::cout << "[WARN] No usable font; instructions will not be shown\n";

    if (!init_loader(app)) return 1;
    XrApp xr;
    if (!xr.init(fov)) {
        xr.shutdown();
        return 1;
    }

    Presenter presenter(&text);
    Session session(*mode, net, presenter);
    bool ended = false;
    while (true) {
        if (!pump(app)) session.request_quit();
        if (!xr.poll_events() ||
            !xr.frame([&](double dt, const ViewGeometry& g) { return session.step(dt, g); })) {
            ended = true;
            break;
        }
        if (session.done()) break;
    }
    if (ended && !session.done()) std::cout << "[WARN] The VR runtime ended the session before calibration finished\n";
    xr.shutdown();
    net.close();
    std::cout << "[INFO] Done\n";
    return 0;
}

}  // namespace

// xr_app.cpp's xrCreateInstance (see CMakeLists.txt): the same call with the
// Android activity chained in, as XR_KHR_android_create_instance requires.
extern "C" XRAPI_ATTR XrResult XRAPI_CALL etvr_create_instance(const XrInstanceCreateInfo* create_info,
                                                              XrInstance* instance) {
    XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android.next = create_info->next;
    android.applicationVM = g_app->activity->vm;
    android.applicationActivity = g_app->activity->clazz;
    std::vector<const char*> extensions(create_info->enabledExtensionNames,
                                        create_info->enabledExtensionNames + create_info->enabledExtensionCount);
    extensions.push_back(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
    XrInstanceCreateInfo info = *create_info;
    info.next = &android;
    info.enabledExtensionCount = (uint32_t)extensions.size();
    info.enabledExtensionNames = extensions.data();
    return xrCreateInstance(&info, instance);
}

void android_main(android_app* app) {
    g_app = app;
    JNIEnv* env = nullptr;
    app->activity->vm->AttachCurrentThread(&env, nullptr);

    const std::string files = app->activity->internalDataPath ? app->activity->internalDataPath : "/data/local/tmp";
    LogBuf log(files + "/eyetrackvr_overlay.log");
    std::streambuf* original = std::cout.rdbuf(&log);

    const int code = run(app, intent_args(app, env), files);
    if (code != 0) std::cout << "[ERROR] The calibration scene could not start\n";

    // Back to the panel that started the calibration.
    ANativeActivity_finish(app->activity);
    while (pump(app)) usleep(10000);
    std::cout.flush();
    std::cout.rdbuf(original);
    app->activity->vm->DetachCurrentThread();
}
