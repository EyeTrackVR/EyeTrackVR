#include "vr/openvr_loader.hpp"

#include <mutex>

#include <nlohmann/json.hpp>

#include "core/log.hpp"
#include "platform/bundle_paths.hpp"
#include "platform/os.hpp"
#include "vr/steamvr_driver_registration.hpp"
#ifdef _WIN32
#include "platform/win_util.hpp"
#else
#include <dlfcn.h>
#endif

namespace etvr {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("openvr_loader");

// The library's C entry points
struct Api {
    uint32_t(VR_CALLTYPE* init)(::vr::EVRInitError* error, ::vr::EVRApplicationType type, const char* startup_info) = nullptr;
    void(VR_CALLTYPE* shutdown)() = nullptr;
    bool(VR_CALLTYPE* is_interface_version_valid)(const char* version) = nullptr;
    void*(VR_CALLTYPE* interface_of)(const char* version, ::vr::EVRInitError* error) = nullptr;
    const char*(VR_CALLTYPE* error_symbol)(::vr::EVRInitError error) = nullptr;
};

#ifdef _WIN32
void* load_library(const fs::path& file, std::string& error) {
    const HMODULE library = LoadLibraryExW(file.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!library) error = win::last_error().message();
    return library;
}
void* find_symbol(void* library, const char* name) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
}
void unload_library(void* library) { FreeLibrary(static_cast<HMODULE>(library)); }
#else
void* load_library(const fs::path& file, std::string& error) {
    void* library = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        const char* reason = dlerror();
        error = reason ? reason : "unknown error";
    }
    return library;
}
void* find_symbol(void* library, const char* name) { return dlsym(library, name); }
void unload_library(void* library) { dlclose(library); }
#endif

template <class Function>
bool resolve(void* library, const char* name, Function& function) {
    function = reinterpret_cast<Function>(find_symbol(library, name));
    return function != nullptr;
}

// Looks for the library until one was found; it is never unloaded
const Api& load_api() {
    static std::mutex mutex;
    static Api loaded;
    static bool ready = false, tried = false;
    std::lock_guard lock(mutex);
    if (ready) return loaded;
    const bool first_try = !std::exchange(tried, true);  // a closed SteamVR is tried again every few seconds
    for (const fs::path& file : openvr_library_paths()) {
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) continue;
        std::string error;
        void* library = load_library(fs::absolute(file, ec), error);
        if (!library) {
            if (first_try) logger.warning("Could not load {}: {}", paths::to_utf8(file), error);
            continue;
        }
        Api api;
        if (resolve(library, "VR_InitInternal2", api.init) && resolve(library, "VR_ShutdownInternal", api.shutdown) &&
            resolve(library, "VR_IsInterfaceVersionValid", api.is_interface_version_valid) &&
            resolve(library, "VR_GetGenericInterface", api.interface_of) &&
            resolve(library, "VR_GetVRInitErrorAsSymbol", api.error_symbol)) {
            loaded = api;
            ready = true;
            logger.debug("OpenVR library: {}", paths::to_utf8(file));
            return loaded;
        }
        if (first_try) logger.warning("{} is too old", paths::to_utf8(file));
        unload_library(library);
    }
    throw OpenVrLibraryMissing("the OpenVR library was not found");
}

// OpenVR's symbol without its "VR": VRInitError_None -> InitError_None
std::string error_name(const char* symbol, int code) {
    if (!symbol || !*symbol) return "error " + std::to_string(code);
    const std::string_view name(symbol);
    return std::string(name.starts_with("VR") ? name.substr(2) : name);
}

[[noreturn]] void throw_init_error(const Api& api, ::vr::EVRInitError error) {
    throw OpenVrInitError(error, error_name(api.error_symbol(error), error));
}

// A text of OpenVR: read(nullptr, 0) gives its size, with the zero at the end
template <class Read>
std::string read_string(const Read& read) {
    std::string value(read(nullptr, 0), '\0');
    if (!value.empty()) read(value.data(), static_cast<uint32_t>(value.size()));
    return value.c_str();
}

template <class Interface>
Interface& interface_of(const Api& api, const char* version) {
    ::vr::EVRInitError error = ::vr::VRInitError_None;
    void* found = api.interface_of(version, &error);
    if (error != ::vr::VRInitError_None || !found) {
        throw_init_error(api, error != ::vr::VRInitError_None ? error : ::vr::VRInitError_Init_InterfaceNotFound);
    }
    return *static_cast<Interface*>(found);
}

OpenVrEvent simple_event(const ::vr::VREvent_t& event) {
    OpenVrEvent out;
    out.type = event.eventType;
    if (event.eventType >= ::vr::VREvent_MouseMove && event.eventType <= ::vr::VREvent_MouseButtonUp) {
        out.mouse_x = event.data.mouse.x;
        out.mouse_y = event.data.mouse.y;
    }
    return out;
}

class Overlays final : public OpenVrOverlays {
public:
    explicit Overlays(::vr::IVROverlay& overlay) : overlay_(overlay) {}

    std::pair<Handle, Handle> create_dashboard_overlay(const std::string& key, const std::string& name) override {
        Handle panel = ::vr::k_ulOverlayHandleInvalid, thumbnail = ::vr::k_ulOverlayHandleInvalid;
        check(overlay_.CreateDashboardOverlay(key.c_str(), name.c_str(), &panel, &thumbnail));
        return {panel, thumbnail};
    }
    Handle create_overlay(const std::string& key, const std::string& name) override {
        Handle overlay = ::vr::k_ulOverlayHandleInvalid;
        check(overlay_.CreateOverlay(key.c_str(), name.c_str(), &overlay));
        return overlay;
    }
    void destroy(Handle overlay) override { check(overlay_.DestroyOverlay(overlay)); }
    void set_width(Handle overlay, float meters) override { check(overlay_.SetOverlayWidthInMeters(overlay, meters)); }
    void set_mouse_input(Handle overlay, float width, float height) override {
        check(overlay_.SetOverlayInputMethod(overlay, ::vr::VROverlayInputMethod_Mouse));
        const ::vr::HmdVector2_t scale = {{width, height}};
        check(overlay_.SetOverlayMouseScale(overlay, &scale));
    }
    void set_image(Handle overlay, const cv::Mat& rgba) override {
        CV_Assert(rgba.type() == CV_8UC4);
        cv::Mat pixels = rgba.isContinuous() ? rgba : rgba.clone();
        check(overlay_.SetOverlayRaw(overlay, pixels.data, static_cast<uint32_t>(pixels.cols), static_cast<uint32_t>(pixels.rows), 4));
    }
    void set_image_file(Handle overlay, const fs::path& file) override {
        check(overlay_.SetOverlayFromFile(overlay, paths::to_utf8(file).c_str()));
    }
    void set_head_transform(Handle overlay, const Matrix34& head_from_overlay) override {
        ::vr::HmdMatrix34_t matrix;
        for (size_t row = 0; row < 3; ++row) {
            for (size_t column = 0; column < 4; ++column) matrix.m[row][column] = head_from_overlay[row][column];
        }
        check(overlay_.SetOverlayTransformTrackedDeviceRelative(overlay, ::vr::k_unTrackedDeviceIndex_Hmd, &matrix));
    }
    void set_visible(Handle overlay, bool visible) override {
        check(visible ? overlay_.ShowOverlay(overlay) : overlay_.HideOverlay(overlay));
    }
    bool poll_event(Handle overlay, OpenVrEvent& event) override {
        ::vr::VREvent_t raw;
        if (!overlay_.PollNextOverlayEvent(overlay, &raw, sizeof(raw))) return false;
        event = simple_event(raw);
        return true;
    }

private:
    void check(::vr::EVROverlayError error) {
        if (error != ::vr::VROverlayError_None) throw OpenVrOverlayError(error, error_name(overlay_.GetOverlayErrorNameFromEnum(error), error));
    }

    ::vr::IVROverlay& overlay_;
};

class Session final : public OpenVrSession {
public:
    explicit Session(const Api& api) : api_(api) {
        ::vr::EVRInitError error = ::vr::VRInitError_None;
        api.init(&error, ::vr::VRApplication_Background, nullptr);
        if (error != ::vr::VRInitError_None) throw_init_error(api, error);
        try {
            if (!api.is_interface_version_valid(::vr::IVRSystem_Version)) throw_init_error(api, ::vr::VRInitError_Init_InterfaceNotFound);
            system_ = &interface_of<::vr::IVRSystem>(api, ::vr::IVRSystem_Version);
            apps_ = &interface_of<::vr::IVRApplications>(api, ::vr::IVRApplications_Version);
        } catch (...) {
            api.shutdown();  // open but unusable: every retry would leak a session
            throw;
        }
    }
    ~Session() override { api_.shutdown(); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    bool poll_event(OpenVrEvent& event) override {
        ::vr::VREvent_t raw;
        if (!system_->PollNextEvent(&raw, sizeof(raw))) return false;
        event = simple_event(raw);
        return true;
    }
    void acknowledge_quit() override { system_->AcknowledgeQuit_Exiting(); }
    std::array<float, 4> projection_raw(::vr::EVREye eye) override {
        std::array<float, 4> edges{};
        system_->GetProjectionRaw(eye, &edges[0], &edges[1], &edges[2], &edges[3]);
        return edges;
    }
    bool hmd_connected() override { return system_->IsTrackedDeviceConnected(::vr::k_unTrackedDeviceIndex_Hmd); }
    std::string hmd_string(::vr::ETrackedDeviceProperty property) override {
        ::vr::ETrackedPropertyError error = ::vr::TrackedProp_Success;
        const auto read = [&](char* text, uint32_t size) {
            return system_->GetStringTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, property, text, size, &error);
        };
        const std::string value = read_string(read);
        if (error != ::vr::TrackedProp_Success) throw OpenVrError(property_error_name(error));
        return value;
    }
    std::pair<bool, ::vr::ETrackedPropertyError> hmd_bool(::vr::ETrackedDeviceProperty property) override {
        ::vr::ETrackedPropertyError error = ::vr::TrackedProp_Success;
        const bool value = system_->GetBoolTrackedDeviceProperty(::vr::k_unTrackedDeviceIndex_Hmd, property, &error);
        return {value, error};
    }
    std::string property_error_name(::vr::ETrackedPropertyError error) override {
        const char* name = system_->GetPropErrorNameFromEnum(error);
        return name && *name ? name : std::to_string(error);
    }
    std::string runtime_version() override {
        const char* version = system_->GetRuntimeVersion();
        return version ? version : "";
    }

    void identify_application(int pid, const std::string& app_key) override {
        check(apps_->IdentifyApplication(static_cast<uint32_t>(pid), app_key.c_str()));
    }
    bool is_application_installed(const std::string& app_key) override { return apps_->IsApplicationInstalled(app_key.c_str()); }
    std::string application_string(const std::string& app_key, ::vr::EVRApplicationProperty property) override {
        ::vr::EVRApplicationError error = ::vr::VRApplicationError_None;
        const auto read = [&](char* text, uint32_t size) {
            return apps_->GetApplicationPropertyString(app_key.c_str(), property, text, size, &error);
        };
        const std::string value = read_string(read);
        if (error == ::vr::VRApplicationError_PropertyNotSet) return "";
        check(error);
        return value;
    }
    void add_application_manifest(const fs::path& manifest) override {
        check(apps_->AddApplicationManifest(paths::to_utf8(manifest).c_str()));
    }
    void remove_application_manifest(const fs::path& manifest) override {
        check(apps_->RemoveApplicationManifest(paths::to_utf8(manifest).c_str()));
    }
    void set_application_auto_launch(const std::string& app_key, bool auto_launch) override {
        check(apps_->SetApplicationAutoLaunch(app_key.c_str(), auto_launch));
    }
    int scene_process_id() override { return static_cast<int>(apps_->GetCurrentSceneProcessId()); }
    std::string application_key_of(int pid) override {
        char key[::vr::k_unMaxApplicationKeyLength] = "";
        const auto error = apps_->GetApplicationKeyByProcessId(static_cast<uint32_t>(pid), key, sizeof(key));
        return error == ::vr::VRApplicationError_None ? key : "";
    }

    OpenVrOverlays& overlays() override {
        if (!overlays_) overlays_ = std::make_unique<Overlays>(interface_of<::vr::IVROverlay>(api_, ::vr::IVROverlay_Version));
        return *overlays_;
    }

private:
    void check(::vr::EVRApplicationError error) {
        if (error != ::vr::VRApplicationError_None) {
            throw OpenVrApplicationError(error, error_name(apps_->GetApplicationsErrorNameFromEnum(error), error));
        }
    }

    const Api& api_;
    ::vr::IVRSystem* system_ = nullptr;
    ::vr::IVRApplications* apps_ = nullptr;
    std::unique_ptr<Overlays> overlays_;
};

}  // namespace

std::unique_ptr<OpenVrSession> open_openvr() { return std::make_unique<Session>(load_api()); }

std::vector<fs::path> openvr_library_paths() {
    if (os::kIsMac) return {};  // no SteamVR there
    const char* const name = os::kIsWindows ? "openvr_api.dll" : "libopenvr_api.so";
    std::vector<fs::path> files = {paths::overlay_dir() / name};
    const auto file = steamvr_driver::openvrpaths_file();
    const auto data = file ? steamvr_driver::read_openvrpaths(*file) : std::nullopt;
    if (!data) return files;
    const auto runtimes = data->find("runtime");
    if (runtimes == data->end() || !runtimes->is_array()) return files;
    for (const auto& runtime : *runtimes) {
        if (!runtime.is_string()) continue;
        const fs::path binaries = paths::from_utf8(runtime.get<std::string>()) / "bin";
        files.push_back(binaries / (os::kIsWindows ? "win64" : os::is_arm64() ? "linuxarm64" : "linux64") / name);
    }
    return files;
}

}  // namespace etvr
