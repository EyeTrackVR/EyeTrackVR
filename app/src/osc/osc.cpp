#include "osc/osc.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/ascii.hpp"
#include "core/log.hpp"
#include "osc/pyvrcft_sender.hpp"
#include "osc/vrcft_module_messenger.hpp"
#include "osc/vrchat_osc_sender.hpp"

namespace etvr {
namespace {

const log::Logger logger("osc");

constexpr double kQueueWaitS = 3600;  // stop() ends it early

bool has_any(const Json& changes, std::initializer_list<const char*> keys) {
    return std::any_of(keys.begin(), keys.end(), [&](const char* key) { return changes.contains(key); });
}

// What a running sender or receiver was built from: a change of any of these restarts it
auto sender_signature(const Settings& s) {
    return std::tuple(s.gui_osc_port, std::string(ascii::trimmed(s.gui_VRCFTModuleIPAddress)), s.gui_VRCFTModulePort, s.gui_use_module, s.gui_pyvrcft,
                      s.gui_pyvrcft_native_face, std::string(ascii::trimmed(s.gui_osc_address)), pyvrcft_receive_port(s), s.gui_babble, s.gui_babble_port,
                      s.gui_foveation_gaze);
}
auto receiver_signature(const Settings& s) {
    return std::tuple(s.gui_ROSC, s.gui_osc_receiver_port, std::string(ascii::trimmed(s.gui_osc_address)), s.gui_osc_oscquery);
}

// The text of a setting that holds an OSC address
std::string setting_text(const Settings& settings, std::string_view name) {
    const Json value = settings_to_json(settings).at(std::string(name));
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// open(), but stop ends the wait: looking up a name can take many seconds. The lookup left behind only touches its own copies.
// nullptr when stopped
std::unique_ptr<OscClient> open_client(const OscClientFactory& open, const OscEndpoint& to, const Event& stop) {
    if (net::is_ipv4(to.host)) return open(to.host, to.port);
    struct Lookup {
        Event ended;  // or stop is set
        std::atomic<bool> done{false};
        std::unique_ptr<OscClient> client;
        std::exception_ptr error;
    };
    const auto lookup = std::make_shared<Lookup>();
    std::thread([lookup, open, to] {
        try {
            lookup->client = open(to.host, to.port);
        } catch (...) {
            lookup->error = std::current_exception();
        }
        lookup->done = true;
        lookup->ended.set();
    }).detach();
    const Event::Watch stopped(&stop, [&] { lookup->ended.set(); });
    lookup->ended.wait();
    if (!lookup->done) return nullptr;
    if (lookup->error) std::rethrow_exception(lookup->error);
    return std::move(lookup->client);
}

// One run of the sender thread, from settings that do not change under it. The rest is read per message
class OscSender {
public:
    OscSender(ConfigStore& config, OscQueue& queue, const OscHooks& hooks, const OscDeps& deps, std::string address, bool use_foveation)
        : config_(config), queue_(queue), hooks_(hooks), deps_(deps), settings_(config.get()->settings), address_(std::move(address)),
          use_foveation_(use_foveation), log_("osc", ThrottledLog::kIntervalS, deps.clock), classic_(deps.clock),
          foveation_(deps.foveation_mutex, deps.gaze_memory_name), thread_([this] { run(); }) {}
    ~OscSender() { stop(); }

    void stop() {
        stop_.set();
        queue_.wake();
        if (thread_.joinable()) thread_.join();
    }

    // Null while the built-in VRCFT output does not run
    std::shared_ptr<VrcftClient> vrcft_client() const {
        std::lock_guard lock(mutex_);
        return vrcft_client_;
    }
    BabbleState babble_state() const {
        std::lock_guard lock(mutex_);
        return babble_ ? babble_->state() : BabbleState::Off;
    }
    void output_camera_face(const FaceShapes& shapes, bool active) {
        if (settings_.gui_pyvrcft && !settings_.gui_babble && config_.get()->face_camera) pyvrcft_.output_face(shapes, active);
    }

private:
    std::unique_ptr<OscClient> make_client(const char* label, std::string_view address, int port) {
        const std::optional<OscEndpoint> to = validate_osc_endpoint(label, address, port);
        if (!to) return nullptr;
        try {
            return open_client(deps_.open_client, *to, stop_);
        } catch (const std::exception& error) {
            logger.error("{} OSC output disabled: cannot send to {}:{} ({})", label, to->host, to->port, error.what());
            return nullptr;
        }
    }

    bool start_pyvrcft(bool endpoint_ok) {
        if (!settings_.gui_pyvrcft) return false;
        if (!endpoint_ok) {  // the same host and port, and why was logged
            logger.error("pyVRCFT sender not started: VRChat OSC endpoint is invalid");
            return false;
        }
        try {
            pyvrcft_.start(settings_, address_, deps_.vrcft);
        } catch (const std::exception& error) {
            logger.error("Failed to start pyVRCFT sender; no eye OSC output this run: {}", error.what());
            return false;
        }
        std::lock_guard lock(mutex_);
        vrcft_client_ = pyvrcft_.client();
        return true;
    }

    void run() {
        log::set_thread_name("osc-sender");
        try {
            const auto vrchat = make_client("VRChat", address_, settings_.gui_osc_port);
            const auto module = make_client("VRCFT module", settings_.gui_VRCFTModuleIPAddress, settings_.gui_VRCFTModulePort);
            if (stop_.is_set()) return;
            SafeOscClient safe_vrchat(vrchat.get(), "VRChat", log_);
            SafeOscClient safe_module(module.get(), "VRCFT module", log_);

            use_pyvrcft_ = start_pyvrcft(vrchat != nullptr);
            // Only then: in the VRCFaceTracking output its own Babble module needs the port
            if (use_pyvrcft_ && settings_.gui_babble) {
                auto babble = std::make_shared<BabbleInput>(
                    settings_.gui_babble_port, [this](const FaceShapes& shapes, bool active) { pyvrcft_.output_face(shapes, active); },
                    deps_.babble);
                babble->start();
                std::lock_guard lock(mutex_);
                babble_ = std::move(babble);
            }
            // For foveated rendering tools on this PC, whatever goes to VRChat
            const auto foveation = use_foveation_ ? make_client("Foveation gaze", kFoveationHost, deps_.foveation_port) : nullptr;
            SafeOscClient safe_foveation(foveation.get(), "Foveation gaze", log_);
            if (foveation) foveation_.start(settings_, safe_foveation);

            while (!stop_.is_set()) {
                const std::optional<OscMessage> message = queue_.pop_for(kQueueWaitS);
                if (!message) continue;
                std::visit([&](const auto& m) { guarded(m, settings_.gui_use_module ? safe_module : safe_vrchat, safe_module); }, *message);
            }
            finish();
        } catch (const std::exception& error) {
            logger.error("OSC sender stopped unexpectedly: {}", error.what());
            finish();
        }
    }

    void finish() {
        std::shared_ptr<BabbleInput> babble;
        {
            std::lock_guard lock(mutex_);
            babble = std::exchange(babble_, nullptr);
            vrcft_client_.reset();
        }
        if (babble) babble->stop();
        pyvrcft_.stop();
        foveation_.stop();
    }

    // One bad message must never stop the output
    template <class Message>
    void guarded(const Message& message, OscClient& output, OscClient& module) {
        try {
            handle(message, output, module);
        } catch (const std::exception& error) {
            constexpr const char* kName = std::is_same_v<Message, EyeInfoMessage>   ? "EYE_INFO"
                                          : std::is_same_v<Message, EyebrowMessage> ? "EYEBROW_INFO"
                                                                                    : "VRCFT_MODULE_INFO";
            log_.write(log::Level::Error, std::string("handler:") + kName,
                       fmt::format("Failed to send OSC message {}: {}", kName, error.what()));
        }
    }

    void handle(const EyeInfoMessage& message, OscClient& output, OscClient&) {
        const ConfigPtr config = config_.get();
        if (hooks_.on_eye_info) hooks_.on_eye_info(message.eye, message.info, is_single_eye(config->eye_display_id));
        try {
            foveation_.output_eye_info(message.eye, message.info, *config);
        } catch (const std::exception& error) {  // must not cost the VRChat send
            log_.write(log::Level::Error, "handler:foveation", fmt::format("Failed to send foveation gaze: {}", error.what()));
        }
        if (use_pyvrcft_) {
            pyvrcft_.output_eye_info(message.eye, message.info, *config);
        } else {
            classic_.output_eye_info(message.eye, message.info, output, *config);
        }
    }
    void handle(const EyebrowMessage& message, OscClient& output, OscClient& module) {
        const ConfigPtr config = config_.get();
        if (use_pyvrcft_) {
            pyvrcft_.output_eyebrow_info(message.eye, message.brow, *config);
        } else {
            classic_.output_eyebrow_info(message.eye, message.brow, output, *config, &output == &module);
        }
    }
    void handle(const VrcftModuleMessage& message, OscClient&, OscClient& module) { send_module_message(message, module); }

    ConfigStore& config_;
    OscQueue& queue_;
    const OscHooks& hooks_;
    const OscDeps& deps_;
    const Settings settings_;
    const std::string address_;
    const bool use_foveation_;
    ThrottledLog log_;
    VrchatOscSender classic_;
    PyVrcftSender pyvrcft_;
    FoveationGazeSender foveation_;
    bool use_pyvrcft_ = false;  // sender thread

    mutable std::mutex mutex_;  // the two below
    std::shared_ptr<VrcftClient> vrcft_client_;
    std::shared_ptr<BabbleInput> babble_;

    Event stop_;
    std::thread thread_;  // last: it uses everything above
};

// Calls the registration hook, which may take seconds, away from the caller
class IntegrationsSync {
public:
    explicit IntegrationsSync(std::function<void(bool)> sync) : sync_(std::move(sync)), thread_([this] { run(); }) {}

    void request(bool enabled) {
        {
            std::lock_guard lock(mutex_);
            wanted_ = enabled;
        }
        changed_.notify_one();
    }
    // Finishes the last request first
    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        if (thread_.joinable()) thread_.join();
    }
    ~IntegrationsSync() { stop(); }

private:
    void run() {
        log::set_thread_name("vr-integrations-sync");
        std::unique_lock lock(mutex_);
        for (;;) {
            changed_.wait(lock, [this] { return wanted_ || stopping_; });
            if (!wanted_) return;
            const bool enabled = *std::exchange(wanted_, std::nullopt);
            lock.unlock();
            try {
                sync_(enabled);
            } catch (const std::exception& error) {
                logger.error("Registering the VR integrations failed: {}", error.what());
            }
            lock.lock();
        }
    }

    const std::function<void(bool)> sync_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<bool> wanted_;
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace

struct OscManager::Impl {
    using SenderSignature = decltype(sender_signature(std::declval<const Settings&>()));
    using ReceiverSignature = decltype(receiver_signature(std::declval<const Settings&>()));
    enum class Phase { New, Running, Stopped };

    Impl(ConfigStore& store, OscQueue& osc_queue, OscHooks osc_hooks, OscDeps osc_deps)
        : config(store), queue(osc_queue), hooks(std::move(osc_hooks)), deps(std::move(osc_deps)) {}

    ConfigStore& config;
    OscQueue& queue;
    const OscHooks hooks;
    const OscDeps deps;
    OscListeners listeners;

    std::mutex restart;  // held while anything starts or stops; everything down to state
    Phase phase = Phase::New;
    std::vector<std::string> followed;  // settings whose addresses are listened on
    std::optional<SenderSignature> sender_built_from;
    std::optional<ReceiverSignature> receiver_built_from;
    std::unique_ptr<IntegrationsSync> integrations;
    std::thread auto_watcher;
    Event auto_stop;

    mutable std::mutex state;  // the pointers, held briefly
    std::shared_ptr<OscSender> sender;
    std::shared_ptr<OscReceiver> receiver;

    std::mutex auto_mutex;
    std::optional<std::string> auto_address;

    std::shared_ptr<OscSender> current_sender() const {
        std::lock_guard lock(state);
        return sender;
    }
    std::shared_ptr<OscReceiver> current_receiver() const {
        std::lock_guard lock(state);
        return receiver;
    }

    bool foveation_enabled(const Settings& settings) const {
        return settings.gui_foveation_gaze && (!hooks.foveation_supported || hooks.foveation_supported());
    }

    // -- the address

    // True when it is a new one
    bool set_auto_address(const streaming_target::Target& target) {
        std::lock_guard lock(auto_mutex);
        return store_auto_address(target);
    }
    bool store_auto_address(const streaming_target::Target& target) {  // auto_mutex held
        if (auto_address == target.address) return false;
        auto_address = target.address;
        logger.info("OSC address auto: sending to {} ({})", target.address, target.source);
        return true;
    }
    std::string target_address(const Settings& settings) {
        if (!streaming_target::is_auto(settings.gui_osc_address)) return std::string(ascii::trimmed(settings.gui_osc_address));
        std::lock_guard lock(auto_mutex);
        // The Steam logs only: asking over mDNS is left to the watcher
        if (!auto_address) store_auto_address(deps.resolve_target(false, nullptr));
        return *auto_address;
    }
    // Follows the streaming PC: a new Steam Link session, a switch between USB and Wi-Fi
    void watch_auto_address() {
        log::set_thread_name("osc-auto-target");
        while (!auto_stop.wait_for(deps.auto_check_interval_s)) {
            if (!streaming_target::is_auto(config.get()->settings.gui_osc_address)) continue;
            try {
                if (!set_auto_address(deps.resolve_target(true, &auto_stop))) continue;
                std::lock_guard lock(restart);
                if (auto_stop.is_set()) return;
                stop_sender();
                start_sender();
            } catch (const std::exception& error) {  // a bad log line must not end the watcher
                logger.error("OSC address auto: could not resolve the streaming PC: {}", error.what());
            }
        }
    }

    // -- starting and stopping, with restart held

    void start_sender() {
        logger.info("Setting up OSC sender");
        const ConfigPtr now = config.get();
        auto started = std::make_shared<OscSender>(config, queue, hooks, deps, target_address(now->settings),
                                                   foveation_enabled(now->settings));
        sender_built_from = sender_signature(now->settings);
        std::lock_guard lock(state);
        sender = std::move(started);
    }
    void stop_sender() {
        if (const auto old = take(sender)) old->stop();
    }
    void start_receiver() {
        const ConfigPtr now = config.get();
        receiver_built_from = receiver_signature(now->settings);
        if (!now->settings.gui_ROSC) return;
        logger.info("Setting up OSC receiver");
        auto started = std::make_shared<OscReceiver>(now->settings, listeners, deps.open_responder, deps.clock);
        started->start();
        std::lock_guard lock(state);
        receiver = std::move(started);
    }
    void stop_receiver() {
        if (const auto old = take(receiver)) old->stop();
    }
    template <class T>
    std::shared_ptr<T> take(std::shared_ptr<T>& pointer) {
        std::lock_guard lock(state);
        return std::exchange(pointer, nullptr);
    }

    // The receiver looks listeners up per message, so a moved address works at once. True when any moved
    bool follow_addresses(const Json& changes, const Settings& settings) {
        bool moved = false;
        for (const std::string& setting : followed) {
            if (!changes.contains(setting)) continue;
            const std::string address = setting_text(settings, setting);
            if (!listeners.move(setting, address)) continue;
            logger.info("OSC {} now listens on {}", setting, address);
            moved = true;
        }
        return moved;
    }
};

OscManager::OscManager(ConfigStore& config, OscQueue& queue, OscHooks hooks, OscDeps deps)
    : impl_(std::make_unique<Impl>(config, queue, std::move(hooks), std::move(deps))) {
    // The built-in VRCFT client never gets these itself while our receiver has the input
    impl_->listeners.add(kAvatarChangeAddress, kAvatarChangeAddress, {[impl = impl_.get()](const OscArgs& args) {
                             const auto sender = impl->current_sender();
                             const auto client = sender ? sender->vrcft_client() : nullptr;
                             if (const auto avatar = single_string(args); client && avatar) client->notify_avatar_change(*avatar);
                         }});
    impl_->listeners.add(kFullFaceAddress, kFullFaceAddress, {[impl = impl_.get()](const OscArgs& args) {
                             const auto sender = impl->current_sender();
                             const auto client = sender ? sender->vrcft_client() : nullptr;
                             if (const auto accepted = single_bool(args); client && accepted) client->notify_full_face_tracking(*accepted);
                         }});
}
OscManager::~OscManager() { shutdown(); }

void OscManager::add_setting_listeners(std::string_view setting, std::vector<OscListener> listeners) {
    std::string address;
    try {
        address = setting_text(impl_->config.get()->settings, setting);
    } catch (const Json::exception&) {
        throw std::out_of_range("no setting named " + std::string(setting));
    }
    std::lock_guard lock(impl_->restart);
    impl_->followed.emplace_back(setting);
    impl_->listeners.add(std::string(setting), std::move(address), std::move(listeners));
}

void OscManager::start() {
    std::lock_guard lock(impl_->restart);
    if (impl_->phase != Impl::Phase::New) return;
    impl_->phase = Impl::Phase::Running;
    impl_->start_sender();
    impl_->start_receiver();
    if (impl_->hooks.sync_integrations) {
        impl_->integrations = std::make_unique<IntegrationsSync>(impl_->hooks.sync_integrations);
        impl_->integrations->request(impl_->foveation_enabled(impl_->config.get()->settings));
    }
    impl_->auto_watcher = std::thread([impl = impl_.get()] { impl->watch_auto_address(); });
}

void OscManager::update(const Json& changes) {
    std::lock_guard lock(impl_->restart);
    if (impl_->phase == Impl::Phase::Stopped) return;
    const ConfigPtr config = impl_->config.get();
    const Settings& settings = config->settings;
    const bool moved = impl_->follow_addresses(changes, settings);
    if (impl_->phase != Impl::Phase::Running) return;

    if (impl_->integrations && changes.contains("gui_foveation_gaze")) impl_->integrations->request(impl_->foveation_enabled(settings));
    const bool restart_sender =
        has_any(changes, {"gui_osc_port", "gui_VRCFTModulePort", "gui_VRCFTModuleIPAddress", "gui_use_module", "gui_pyvrcft",
                          "gui_pyvrcft_native_face", "gui_osc_address", "gui_osc_receiver_port", "gui_ROSC", "gui_osc_oscquery",
                          "gui_babble", "gui_babble_port", "gui_foveation_gaze"}) &&
        impl_->sender_built_from != sender_signature(settings);
    bool restart_receiver = has_any(changes, {"gui_ROSC", "gui_osc_receiver_port", "gui_osc_address", "gui_osc_oscquery"}) &&
                            impl_->receiver_built_from != receiver_signature(settings);
    if (moved) {  // VRChat has to be told
        const auto receiver = impl_->current_receiver();
        restart_receiver |= receiver && receiver->oscquery_port() != 0;
    }
    // Ports are released before anything binds them again
    if (restart_receiver) impl_->stop_receiver();
    if (restart_sender) {
        impl_->stop_sender();
        impl_->start_sender();
    }
    if (restart_receiver) impl_->start_receiver();
}

void OscManager::shutdown() {
    impl_->auto_stop.set();
    std::thread watcher;
    std::unique_ptr<IntegrationsSync> integrations;
    {
        std::lock_guard lock(impl_->restart);
        if (std::exchange(impl_->phase, Impl::Phase::Stopped) != Impl::Phase::Running) return;
        impl_->stop_sender();
        impl_->stop_receiver();
        watcher = std::move(impl_->auto_watcher);
        integrations = std::move(impl_->integrations);
    }
    if (watcher.joinable()) watcher.join();  // it may have been waiting for that lock
    if (integrations) integrations->stop();
    if (impl_->hooks.close_integrations) impl_->hooks.close_integrations();
}

std::string OscManager::target_address() { return impl_->target_address(impl_->config.get()->settings); }

BabbleState OscManager::babble_state() const {
    const auto sender = impl_->current_sender();
    return sender ? sender->babble_state() : BabbleState::Off;
}

void OscManager::output_camera_face(const FaceShapes& shapes, bool active) {
    if (const auto sender = impl_->current_sender()) sender->output_camera_face(shapes, active);
}

std::optional<int> OscManager::receiver_port() const {
    const auto receiver = impl_->current_receiver();
    if (!receiver || !receiver->bound()) return std::nullopt;
    return receiver->port();
}

}  // namespace etvr
