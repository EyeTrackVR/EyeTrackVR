#include "vr/dfr_monitor.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <system_error>
#include <thread>

#include "platform/net.hpp"
#include "platform/os.hpp"
#include "platform/process.hpp"
#include "vr/openvr_loader.hpp"
#include "vr/path_text.hpp"

namespace etvr::dfr_monitor {
namespace {

using Emit = std::function<void(const Json&)>;

Json scene_message(OpenVrSession& session, int pid, const std::function<std::string(int)>& exe_of) {
    Json message = {{"type", "scene"}, {"pid", pid}};
    if (!pid) return message;
    const std::string key = session.application_key_of(pid), exe = exe_of(pid);
    std::string name;
    if (!key.empty()) {
        try {
            name = session.application_string(key, ::vr::VRApplicationProperty_Name_String);
        } catch (const OpenVrError&) {
            // the program's file name, then
        }
    }
    if (name.empty()) name = path_text::windows_name(exe);
    message["key"] = key.empty() ? "pid." + std::to_string(pid) : key;
    message["name"] = name.empty() ? key : name;
    message["exe"] = exe;
    return message;
}

// True when SteamVR quits
bool steamvr_quits(OpenVrSession& session, const Emit& emit) {
    OpenVrEvent event;
    while (session.poll_event(event)) {
        if (event.type != ::vr::VREvent_Quit) continue;
        session.acknowledge_quit();
        emit({{"type", "quit"}});
        return true;
    }
    return false;
}

// The panel, made with the first state. A failure ends it for good, and the reports of games go on
class Panel {
public:
    Panel(OpenVrSession& session, const Emit& emit, const ReadGaze& read_gaze) : session_(session), emit_(emit), read_gaze_(read_gaze) {}

    void show(const Json& state) {
        if (failed_) return;
        guarded("unavailable", [&] {
            if (!dashboard_) dashboard_ = std::make_unique<Dashboard>(session_.overlays(), emit_, read_gaze_);
            dashboard_->set_state(dashboard::panel_state_from_json(state));
        });
    }
    void poll() {
        if (dashboard_) guarded("stopped", [&] { dashboard_->poll(); });
    }
    bool open() const { return dashboard_ != nullptr; }
    bool marker_on() const { return dashboard_ && dashboard_->marker_on(); }

private:
    template <class Work>
    void guarded(const char* what, const Work& work) {
        try {
            work();
        } catch (const AppGone&) {
            throw;
        } catch (const std::exception& e) {
            dashboard_.reset();
            failed_ = true;
            emit_({{"type", "error"}, {"message", fmt::format("dashboard {} ({})", what, e.what())}});
        }
    }

    OpenVrSession& session_;
    const Emit& emit_;
    const ReadGaze& read_gaze_;
    std::unique_ptr<Dashboard> dashboard_;
    bool failed_ = false;
};

}  // namespace

int monitor(const Emit& emit, const Event& stop, BoundedQueue<Json>& inbox, const Options& options) {
    std::unique_ptr<OpenVrSession> session;
    try {
        session = options.open ? options.open() : open_openvr();
    } catch (const OpenVrError& e) {
        emit({{"type", "error"}, {"message", fmt::format("SteamVR not available ({})", e.what())}});
        return 1;
    }
    // On Linux it would name Wine's loader, not the game
    const std::function<std::string(int)> exe_of =
        options.exe_of ? options.exe_of : [](int pid) { return os::kIsWindows ? process::executable_of(pid) : std::string(); };
    // The headset's view of each eye, for the app's foveation gaze
    emit({{"type", "hmd"}, {"left", session->projection_raw(::vr::Eye_Left)}, {"right", session->projection_raw(::vr::Eye_Right)}});

    Panel panel(*session, emit, options.read_gaze);
    std::optional<int> last;
    double next_scene = 0;
    while (!stop.is_set()) {
        if (steamvr_quits(*session, emit)) return 0;
        if (const double now = now_s(); now >= next_scene) {
            next_scene = now + options.scene_poll_s;
            const int pid = std::max(session->scene_process_id(), 0);
            if (pid != last) {
                last = pid;
                emit(scene_message(*session, pid, exe_of));
            }
        }
        while (const auto message = inbox.try_pop()) {
            const auto type = message->find("type");
            if (type != message->end() && *type == "state") panel.show(*message);
        }
        panel.poll();
        os::set_timer_resolution(panel.marker_on());  // else Windows waits 16 ms and the ring lags
        stop.wait_for(!panel.open() ? std::min(options.scene_poll_s, 0.2) : panel.marker_on() ? options.marker_tick_s : options.tick_s);
    }
    return 0;
}

int run(int port, const Options& options) {
    try {
        net::TcpSocket socket = net::TcpSocket::connect(net::kLoopback, static_cast<uint16_t>(port), 5);
        Event stop;
        BoundedQueue<Json> inbox(64);
        std::thread reader([&] {
            try {
                std::string line;
                while (socket.read_line(line, -1)) {
                    Json message = Json::parse(line, nullptr, false);
                    if (message.is_object()) inbox.push_latest(std::move(message));
                }
            } catch (const std::system_error&) {
                // the app is gone
            }
            stop.set();
        });
        const auto emit = [&](const Json& message) {
            try {
                socket.send_all(message.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n");
            } catch (const std::system_error&) {
                throw AppGone();
            }
        };
        int code = 1;
        try {
            code = monitor(emit, stop, inbox, options);
        } catch (const AppGone&) {
            code = 0;
        } catch (const std::exception&) {
            // the app starts another one
        }
        socket.shutdown_send();  // after the last line, which the app still reads
        socket.shutdown();
        reader.join();
        return code;
    } catch (const std::exception&) {
        return 1;
    }
}

}  // namespace etvr::dfr_monitor
