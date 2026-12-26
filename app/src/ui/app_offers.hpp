// Questions the app asks by itself: a Quest that changed how it works, and other face tracking apps that run next to it
// (AppUI._check_quest_switch and _check_face_apps in eyetrackapp.py)
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "camera/quest_link.hpp"
#include "core/clock.hpp"
#include "core/config.hpp"
#include "osc/vrcft_app.hpp"

namespace etvr {

// The outside world; tests replace it
struct AppOfferChecks {
    std::function<std::optional<QuestSwitchOffer>()> quest = quest_link::current_switch_offer;
    vrcft_app::ProcessCheck running = vrcft_app::process_running;  // on a worker thread, as it lists the processes
    std::function<bool()> module_missing = [] { return vrcft_app::module_missing(); };  // on that thread too
    std::function<double()> clock = now_s;
};

// UI thread only
class AppOffers {
public:
    using SetSources = std::function<void(const CaptureSource& left, const CaptureSource& right)>;

    // set_sources: the user takes the Quest's offer. config must outlive this
    AppOffers(ConfigStore& config, SetSources set_sources, AppOfferChecks checks = {});
    ~AppOffers();  // waits for the process list
    AppOffers(const AppOffers&) = delete;
    void wait_for_check();

    // Every frame. It asks on the Tracking page only. paused: cameras are off in the background
    void tick(bool tracking_page, bool window_visible, bool paused);

private:
    enum class Face { Vrcft, Babble };

    void check_quest();
    void check_face_apps();
    void ask_face_app(Face app, bool babble, bool module_missing);

    ConfigStore& config_;
    const SetSources set_sources_;
    const AppOfferChecks checks_;
    const std::shared_ptr<char> alive_ = std::make_shared<char>();
    bool tracking_page_ = false, window_visible_ = false;

    double quest_next_ = 0;
    std::optional<std::pair<std::string, std::string>> quest_seen_;  // address and mode already asked about

    double face_next_ = 0;
    bool face_busy_ = false;     // looking, or a question is open
    std::set<Face> face_later_;  // closed without an answer: asked again on the next start
    std::thread face_check_;
};

}  // namespace etvr
