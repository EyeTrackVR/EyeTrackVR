#include "ui/app_offers.hpp"

#include <nlohmann/json.hpp>

#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "osc/babble_input.hpp"
#include "ui/dialogs.hpp"

namespace etvr {

namespace {
const log::Logger logger("app_offers");
constexpr double kQuestIntervalS = 1.0;
}  // namespace

AppOffers::AppOffers(ConfigStore& config, SetSources set_sources, AppOfferChecks checks)
    : config_(config), set_sources_(std::move(set_sources)), checks_(std::move(checks)) {}

AppOffers::~AppOffers() { wait_for_check(); }

void AppOffers::wait_for_check() {
    if (face_check_.joinable()) face_check_.join();
}

void AppOffers::tick(bool tracking_page, bool window_visible, bool paused) {
    tracking_page_ = tracking_page;
    window_visible_ = window_visible;
    if (!paused) check_quest();
    check_face_apps();
}

// Asks once when the Quest app starts tracking for this PC, or goes back to sending its cameras
void AppOffers::check_quest() {
    const double now = checks_.clock();
    if (now < quest_next_) return;
    quest_next_ = now + kQuestIntervalS;
    const std::optional<QuestSwitchOffer> offer = checks_.quest();
    if (!offer) {
        quest_seen_.reset();
        return;
    }
    const std::pair key(offer->device.address, offer->device.mode);
    if (key == quest_seen_ || !tracking_page_) return;
    quest_seen_ = key;
    const char* message = offer->device.mode == kQuestModeTrack ? "camera.quest_switch_track" : "camera.quest_switch_stream";
    dialogs::ask_yes_no(tr("camera.quest_switch_title"), tr(message, {{"name", offer->device.name}}),
                        [this, alive = std::weak_ptr(alive_), left = offer->left, right = offer->right](bool yes) {
                            if (yes && !alive.expired()) set_sources_(left, right);
                        });
}

// Asks once when VRCFaceTracking runs next to the built-in VRCFT output (both send to VRChat), or Babble without it
void AppOffers::check_face_apps() {
    const double now = checks_.clock();
    if (now < face_next_ || face_busy_) return;
    face_next_ = now + vrcft_app::kCheckIntervalS;
    if (!tracking_page_ || !window_visible_) return;  // nobody would see the question
    face_busy_ = true;
    wait_for_check();  // it has posted its result
    face_check_ = std::thread([this, alive = std::weak_ptr(alive_), config = config_.get(), checks = checks_] {
        log::set_thread_name("FaceApps");
        std::optional<Face> found;
        bool babble = false, missing = false;
        try {
            if (vrcft_app::should_offer(config->settings, checks.running)) {
                found = Face::Vrcft;
                babble = babble::app_running(checks.running);
                missing = checks.module_missing();
            } else if (babble::should_offer(config->settings, checks.running)) {
                found = Face::Babble;
            }
        } catch (const std::exception& e) {
            logger.warning("Could not look for other face tracking apps: {}", e.what());
        }
        ui_thread::post([this, alive, found, babble, missing] {
            if (alive.expired()) return;
            if (found && !face_later_.contains(*found) && tracking_page_ && window_visible_)
                ask_face_app(*found, babble, missing);
            else
                face_busy_ = false;
        });
    });
}

void AppOffers::ask_face_app(Face app, bool babble, bool module_missing) {
    std::string title, message, yes, no;
    Json on_yes, on_no;
    if (app == Face::Babble) {
        title = tr("osc.babble_offer_title");
        message = tr("osc.babble_offer");
        on_yes = {{"gui_babble", true}};
        on_no = {{"gui_babble_offer", false}};
    } else {
        title = tr("osc.vrcft_offer_title");
        if (babble) {
            // Babble's mouth can go either way. Its port is free once VRCFaceTracking is closed
            message = tr("osc.vrcft_offer_babble");
            yes = tr("osc.vrcft_use_etvr");
            no = tr("osc.vrcft_use_vrcft");
            on_yes = {{"gui_babble", true}, {"gui_vrcft_offer", false}};
            on_no = vrcft_app::output_settings();
        } else {
            message = tr("osc.vrcft_offer");
            on_yes = vrcft_app::output_settings();
            on_no = {{"gui_vrcft_offer", false}};
        }
        if (module_missing) message += "\n\n" + tr("osc.vrcft_offer_module");
    }
    dialogs::ask_yes_no_later(
        title, message,
        [this, alive = std::weak_ptr(alive_), app, on_yes, on_no](std::optional<bool> answer) {
            if (alive.expired()) return;
            face_busy_ = false;
            if (answer)
                config_.update(*answer ? on_yes : on_no, true);
            else
                face_later_.insert(app);
        },
        yes, no);
}

}  // namespace etvr
