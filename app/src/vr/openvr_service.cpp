#include "vr/openvr_service.hpp"

#include <atomic>
#include <mutex>
#include <thread>

#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "platform/os.hpp"
#include "vr/openvr_loader.hpp"
#include "vr/path_text.hpp"

namespace etvr {
namespace {

namespace fs = std::filesystem;
const log::Logger logger("openvr_service");
constexpr const char* kSetting = "gui_openvr_autostart";

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return path_text::native_key(fs::absolute(a, ec)) == path_text::native_key(fs::absolute(b, ec));
}

// The script in the arguments of a registration written by the Python app run from source, unquoted as shlex.split does.
// "" without arguments, all of them when a quote never ends
std::string first_argument(const std::string& arguments) {
    const size_t start = arguments.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    std::string word;
    char quote = 0;
    for (size_t i = start; i < arguments.size(); ++i) {
        const char c = arguments[i];
        if (quote) {
            if (c == quote) {
                quote = 0;
                if (os::kIsWindows) break;  // there a word ends with its quote
            } else if (!os::kIsWindows && quote == '"' && c == '\\' && i + 1 < arguments.size() &&
                       (arguments[i + 1] == '"' || arguments[i + 1] == '\\')) {
                word += arguments[++i];
            } else {
                word += c;
            }
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            break;
        } else if ((c == '"' || c == '\'') && (!os::kIsWindows || i == start)) {
            quote = c;
        } else if (!os::kIsWindows && c == '\\') {
            if (++i == arguments.size()) return arguments;
            word += arguments[i];
        } else {
            word += c;
        }
    }
    return quote ? arguments : word;
}

std::unique_ptr<OpenVrSession> connect(const OpenVrServiceDeps& deps) {
    std::unique_ptr<OpenVrSession> session;
    try {
        session = deps.open ? deps.open() : open_openvr();
    } catch (const OpenVrLibraryMissing&) {
        throw OpenVrServiceError("SteamVR might not be installed");
    } catch (const OpenVrInitError& e) {
        switch (e.code) {
            case ::vr::VRInitError_Init_NoServerForBackgroundApp: throw SteamVrNotRunning("SteamVR is not running");
            case ::vr::VRInitError_Init_HmdNotFound:
            case ::vr::VRInitError_Init_HmdNotFoundPresenceFailed: throw OpenVrServiceError("No headset connected");
            case ::vr::VRInitError_Init_PathRegistryNotFound: throw OpenVrServiceError("SteamVR might not be installed");
            default: throw OpenVrServiceError(fmt::format("Unknown SteamVR initialization error ({})", e.what()));
        }
    } catch (const OpenVrError& e) {
        throw OpenVrServiceError(fmt::format("Unknown SteamVR initialization error ({})", e.what()));
    }
    // Tells SteamVR this process is the auto-launch app
    try {
        session->identify_application(process::current_pid(), kOpenVrAppKey);
    } catch (const OpenVrError& e) {
        logger.debug("identifyApplication failed: {}", e.what());
    }
    return session;
}

[[noreturn]] void throw_failed(const char* action, const OpenVrError& error) {
    throw OpenVrServiceError(fmt::format("{} failed: {}", action, error.what()));
}

}  // namespace

bool vrserver_running() { return process::running("vrserver").value_or(!os::kIsMac); }

nlohmann::ordered_json openvr_manifest(const fs::path& binary, const fs::path& working_dir) {
    nlohmann::ordered_json app;
    app["app_key"] = kOpenVrAppKey;
    app["launch_type"] = "binary";
    app["is_dashboard_overlay"] = true;
    app["working_directory"] = path_text::native_text(working_dir);
    app["strings"]["en_us"]["name"] = "EyeTrackVR";
    app["strings"]["en_us"]["description"] = "EyeTrackVR translates a camera feed into eye/face tracking data.";
    app[os::kIsWindows ? "binary_path_windows" : os::kIsMac ? "binary_path_osx" : "binary_path_linux"] = path_text::native_text(binary);
    nlohmann::ordered_json manifest;
    manifest["source"] = "builtin";
    manifest["applications"].push_back(std::move(app));
    return manifest;
}

struct OpenVrService::Impl {
    explicit Impl(OpenVrServiceDeps d) : deps(std::move(d)) {
        if (!deps.server_running) deps.server_running = vrserver_running;
        std::error_code ec;
        manifest = fs::absolute((deps.manifest_dir.empty() ? deps.app_dir : deps.manifest_dir) / kOpenVrManifestName, ec);
    }

    OpenVrServiceDeps deps;
    fs::path manifest;
    std::function<void(const std::string&)> on_failed;

    std::mutex mutex;  // all calls to SteamVR, and everything up to the atomics
    std::unique_ptr<OpenVrSession> session;
    bool auto_launch_pending = false;  // turned on while SteamVR was closed: switch its auto-launch on once it runs
    double next_reconnect = -1e300;
    double next_liveness = -1e300;
    std::thread connector, liveness;

    std::atomic<bool> autostart{false}, connected{false}, registered{false};
    std::atomic<bool> connecting{false}, checking{false}, server_gone{false}, closed{false};

    // Holds the mutex, and shows a session opened under it once the registration was tried
    class Lock {
    public:
        explicit Lock(Impl& s) : s_(s), lock_(s.mutex) {}
        ~Lock() { s_.connected = s_.session != nullptr; }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;

    private:
        Impl& s_;
        std::lock_guard<std::mutex> lock_;
    };

    // ---- Below: with mutex held

    void open_session() {
        if (session) return;
        session = connect(deps);
        server_gone = false;
    }

    void close_session() {
        session.reset();
        connected = false;
        registered = false;
    }

    void write_manifest() { paths::atomic_write(manifest, openvr_manifest(deps.binary, deps.app_dir).dump(2, ' ', true)); }

    // The one older versions wrote next to the app, "" when there is none
    fs::path old_manifest() const {
        const fs::path old = deps.app_dir / kOpenVrManifestName;
        std::error_code ec;
        return fs::is_regular_file(old, ec) && !same_file(old, manifest) ? old : fs::path();
    }

    // Drops a registration of this app key that points at another install
    void remove_stale_registration() {
        std::string old_binary, old_arguments;
        try {
            if (!session->is_application_installed(kOpenVrAppKey)) return;
            old_binary = session->application_string(kOpenVrAppKey, ::vr::VRApplicationProperty_BinaryPath_String);
            old_arguments = session->application_string(kOpenVrAppKey, ::vr::VRApplicationProperty_Arguments_String);
        } catch (const OpenVrError&) {
            return;
        }
        const std::string script = first_argument(old_arguments);
        const bool same_install = !old_binary.empty() && same_file(paths::from_utf8(old_binary), deps.binary) && script.empty();
        std::vector<fs::path> stale;
        if (!same_install) {
            for (const std::string& file : {old_binary, script}) {
                if (!file.empty()) stale.push_back(paths::from_utf8(file).parent_path() / kOpenVrManifestName);
            }
        }
        const fs::path old = old_manifest();
        if (!old.empty()) stale.push_back(old);
        for (const fs::path& file : stale) {
            if (same_file(file, manifest)) continue;
            try {
                session->remove_application_manifest(file);
                logger.info("Removed stale SteamVR registration {}", paths::to_utf8(file));
            } catch (const OpenVrError& e) {
                logger.warning("Could not remove stale SteamVR registration {}: {}", paths::to_utf8(file), e.what());
            }
        }
        std::error_code ec;
        if (!old.empty()) fs::remove(old, ec);
    }

    void add_manifest() {
        constexpr const char* kAction = "Register manifest";
        try {
            try {
                session->add_application_manifest(manifest);
            } catch (const OpenVrApplicationError& e) {
                if (e.code != ::vr::VRApplicationError_AppKeyAlreadyExists) throw;
                // A registration we could not identify still holds the key: replace it
                session->remove_application_manifest(manifest);
                session->add_application_manifest(manifest);
            }
        } catch (const OpenVrError& e) {
            throw_failed(kAction, e);
        }
    }

    // Writes the manifest and registers it. The first registration always turns auto-launch on: opting in means that
    void register_app(bool enable_auto_launch) {
        if (!enable_auto_launch) {
            try {
                enable_auto_launch = !session->is_application_installed(kOpenVrAppKey);
            } catch (const OpenVrError&) {
                enable_auto_launch = true;
            }
        }
        write_manifest();
        remove_stale_registration();
        add_manifest();
        if (enable_auto_launch) {
            try {
                session->set_application_auto_launch(kOpenVrAppKey, true);
            } catch (const OpenVrError& e) {
                throw_failed("Enable auto-launch", e);
            }
        }
        registered = true;
        auto_launch_pending = false;
        logger.info("Registered EyeTrackVR {}", enable_auto_launch ? "for SteamVR auto-launch"
                                                                  : "with SteamVR (auto-launch left as set in SteamVR)");
    }

    // Best effort: with SteamVR closed, deleting the manifest is enough
    void unregister_app() {
        std::vector<fs::path> manifests = {manifest};
        if (const fs::path old = old_manifest(); !old.empty()) manifests.push_back(old);
        try {
            open_session();
            try {
                session->set_application_auto_launch(kOpenVrAppKey, false);
            } catch (const OpenVrError& e) {
                logger.warning("Could not turn off SteamVR auto-launch: {}", e.what());
            }
            for (const fs::path& file : manifests) {
                try {
                    session->remove_application_manifest(file);
                } catch (const OpenVrError& e) {
                    logger.warning("Could not remove SteamVR registration {}: {}", paths::to_utf8(file), e.what());
                }
            }
        } catch (const OpenVrServiceError&) {
        }
        registered = false;
        auto_launch_pending = false;
        std::error_code ec;
        for (const fs::path& file : manifests) fs::remove(file, ec);
    }

    // ---- Workers. Each clears its flag last, after letting go of the mutex, so that joining it never waits long

    // Connects to a SteamVR that started after us, then registers
    void connect_in_background() {
        log::set_thread_name("SteamVRConnect");
        try {
            const Lock lock(*this);
            if (!session && autostart && !closed) {
                open_session();
                try {
                    register_app(auto_launch_pending);
                } catch (const std::exception& e) {
                    logger.warning("SteamVR auto-launch registration failed ({})", e.what());
                }
                logger.info("Connected to SteamVR");
            }
        } catch (const OpenVrServiceError&) {
            // still closed: tried again later
        } catch (const std::exception& e) {
            logger.error("SteamVR connection attempt failed: {}", e.what());
        }
        connecting = false;
    }

    void check_liveness() {
        log::set_thread_name("SteamVRLiveness");
        try {
            server_gone = !deps.server_running();
        } catch (const std::exception& e) {
            logger.debug("Could not check whether SteamVR is running: {}", e.what());
        }
        checking = false;
    }

    template <class Work>
    static void start_worker(std::thread& thread, std::atomic<bool>& busy, Work work) {
        if (thread.joinable()) thread.join();  // it has finished: busy was false
        busy = true;
        try {
            thread = std::thread(std::move(work));
        } catch (const std::system_error& e) {
            busy = false;  // tried again at the next interval
            logger.warning("SteamVR worker not started: {}", e.what());
        }
    }
};

OpenVrService::OpenVrService(OpenVrServiceDeps deps) : impl_(std::make_unique<Impl>(std::move(deps))) {}
OpenVrService::~OpenVrService() { shutdown(); }

void OpenVrService::start(bool autostart) {
    Impl& s = *impl_;
    if (s.closed) return;
    s.autostart = autostart;
    if (!autostart) return;
    const Impl::Lock lock(s);
    if (s.closed) return;
    try {
        s.open_session();
        s.register_app(false);
    } catch (const OpenVrServiceError& e) {
        logger.info("SteamVR auto-launch not registered yet ({})", e.what());
    } catch (const std::exception& e) {
        logger.warning("SteamVR auto-launch manifest could not be written ({})", e.what());
    }
}

void OpenVrService::set_autostart(bool enabled) {
    Impl& s = *impl_;
    if (s.closed) return;
    s.autostart = enabled;
    const Impl::Lock lock(s);
    if (s.closed) return;  // shut down while waiting: a session or worker started now would be left over
    if (!enabled) {
        s.unregister_app();
        s.close_session();
        return;
    }
    try {
        s.open_session();
        s.register_app(true);  // the user just turned it on: an explicit opt-in to auto-launch
    } catch (const SteamVrNotRunning&) {
        s.auto_launch_pending = true;
        logger.info("SteamVR not running; auto-launch will be registered as soon as SteamVR starts.");
        try {
            s.write_manifest();  // so that SteamVR can find it by itself
        } catch (const fs::filesystem_error& e) {
            logger.debug("SteamVR manifest not written: {}", e.what());
        }
        s.next_reconnect = -1e300;
    }
}

void OpenVrService::on_config_update(const Json& changes) {
    Impl& s = *impl_;
    const auto change = changes.find(kSetting);
    if (s.closed || change == changes.end() || !change->is_boolean()) return;
    try {
        set_autostart(change->get<bool>());
    } catch (const std::exception& e) {
        {
            std::lock_guard lock(s.mutex);
            s.autostart = false;
            s.auto_launch_pending = false;
            s.close_session();  // nothing polls it now: left open, it would never answer SteamVR's quit
        }
        logger.warning("Cannot enable steamvr autostart: {}", e.what());
        if (s.on_failed) ui_thread::post([on_failed = s.on_failed, reason = std::string(e.what())] { on_failed(reason); });
    }
}

void OpenVrService::set_on_failed(std::function<void(const std::string& reason)> on_failed) { impl_->on_failed = std::move(on_failed); }

bool OpenVrService::poll_quit_event() {
    Impl& s = *impl_;
    if (!s.autostart) return false;
    std::unique_lock lock(s.mutex, std::try_to_lock);
    if (!lock || s.closed) return false;  // connecting or registering: the next frame polls
    const double now = s.deps.clock();
    if (!s.session) {
        if (!s.connecting && now >= s.next_reconnect) {
            s.next_reconnect = now + kSteamVrReconnectS;
            Impl::start_worker(s.connector, s.connecting, [&s] { s.connect_in_background(); });
        }
        return false;
    }
    if (s.server_gone.exchange(false)) {
        // Crashed or killed: no quit event will ever come
        logger.info("SteamVR is gone; waiting for it to start again");
        s.close_session();
        s.next_reconnect = now + kSteamVrReconnectS;
        return false;
    }
    if (!s.checking && now >= s.next_liveness) {
        s.next_liveness = now + kSteamVrLivenessS;
        Impl::start_worker(s.liveness, s.checking, [&s] { s.check_liveness(); });
    }
    try {
        OpenVrEvent event;
        while (s.session->poll_event(event)) {
            if (event.type != ::vr::VREvent_Quit) continue;
            try {
                s.session->acknowledge_quit();
            } catch (const std::exception& e) {
                logger.debug("acknowledgeQuit_Exiting failed: {}", e.what());
            }
            s.close_session();
            return true;
        }
    } catch (const std::exception& e) {
        logger.debug("SteamVR poll failed: {}", e.what());
        s.close_session();
    }
    return false;
}

void OpenVrService::shutdown() {
    Impl& s = *impl_;
    s.closed = true;
    std::thread connector, liveness;
    {
        std::lock_guard lock(s.mutex);
        s.close_session();
        connector.swap(s.connector);
        liveness.swap(s.liveness);
    }
    if (connector.joinable()) connector.join();
    if (liveness.joinable()) liveness.join();
}

bool OpenVrService::autostart() const { return impl_->autostart; }
bool OpenVrService::connected() const { return impl_->connected; }
bool OpenVrService::registered() const { return impl_->registered; }
fs::path OpenVrService::manifest_path() const { return impl_->manifest; }

}  // namespace etvr
