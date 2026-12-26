#include "pipeline/tracking_controller.hpp"

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

#include "camera/quest_link.hpp"
#include "camera/source_address.hpp"
#include "core/ascii.hpp"
#include "core/calibration_state.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "pipeline/background_mode.hpp"

namespace etvr {
namespace {

const log::Logger logger("tracking_controller");

constexpr double kSaveDelayS = 0.45;
constexpr double kStopWaitS = 1.0;  // for the threads of both eyes: the UI stands still meanwhile

using Sources = std::pair<CaptureSource, CaptureSource>;  // left, right

Sources sources_of(const SourceFields& fields, const SourceMap& labels) {
    return {normalize_camera_input(fields.left, labels), normalize_camera_input(fields.right, labels)};
}

}  // namespace

// ---- Setup modes and source fields

std::string startup_setup_mode(const Config& config, bool on_steam_frame) {
    const std::string& mode = config.settings.gui_setup_mode;
    if (mode == "bigscreen" || (mode == "frame" && on_steam_frame)) return mode;
    const bool no_source = !has_source(config.left_eye.capture_source) && !has_source(config.right_eye.capture_source);
    return on_steam_frame && no_source ? "frame" : "etvr";
}

SourceFields fields_for_mode(std::string_view mode, const SourceFields& fields, const SourceMap& labels) {
    if (mode == "frame") return {kFrameLeftSource, kFrameRightSource};
    const auto kept = [&](const std::string& field) {
        // The PSVR2's picture holds both eyes: only Bigscreen mode splits it
        const bool psvr2 = is_psvr2_source(normalize_camera_input(field, labels));
        if (is_frame_capture_source(field) || (psvr2 && mode != "bigscreen")) return std::string();
        return std::string(ascii::trimmed(field));
    };
    return {kept(fields.left), kept(fields.right)};
}

ReboundEyes rebind_fields(SourceFields& fields, SourceMap& labels, EyeId eye, std::string_view new_source) {
    const std::string name = parse_uvc_named_source(new_source).first;
    const Sources old = sources_of(fields, labels);
    const bool one_camera = has_source(old.first) && old.first == old.second;
    const auto move = [&](std::string& field, const CaptureSource& source) {
        // The user may have picked another camera since
        if (!is_uvc_named_source(source) || parse_uvc_named_source(source_text(source)).first != name) return false;
        const std::string label(ascii::trimmed(field));
        if (labels.source_of(label)) labels.set(label, new_source);
        else field = new_source;
        return true;
    };
    ReboundEyes moved;
    if (one_camera || eye == EyeId::Left) moved.left = move(fields.left, old.first);
    if (one_camera || eye != EyeId::Left) moved.right = move(fields.right, old.second);
    return moved;
}

// ---- The controller

struct TrackingController::Impl {
    Impl(ConfigStore& store, OscQueue& osc, TrackingControllerDeps with, bool start_paused)
        : store(store), deps(std::move(with)), right(EyeId::Right, store, osc, deps.eye), left(EyeId::Left, store, osc, deps.eye),
          psvr2_labels(psvr2_entries(deps.psvr2_supported)), labels(psvr2_labels), paused(start_paused), scanner(deps.searches) {
        const ConfigPtr config = store.get();
        fields = {source_text(config->left_eye.capture_source), source_text(config->right_eye.capture_source)};
        enter_mode(startup_setup_mode(*config, deps.steam_frame));
    }

    ~Impl() { request_stop(); }

    static SourceMap psvr2_entries(bool supported) {
        SourceMap map;
        for (const auto& [label, source] : psvr2::dropdown_sources(supported)) map.set(label, source);
        return map;
    }

    EyeRuntime& eye(EyeId id) { return id == EyeId::Left ? left : right; }
    std::vector<EyeRuntime*> started() {
        std::vector<EyeRuntime*> out;
        for (EyeRuntime* eye : {&right, &left})
            if (eye->started()) out.push_back(eye);
        return out;
    }

    // ---- Starting and stopping

    // The left eye first: it may use the right one's camera
    void stop_eyes(double timeout_s, bool warn) {
        left.request_stop();
        right.request_stop();
        const double deadline = now_s() + timeout_s;
        left.stop(std::max(0.0, deadline - now_s()), warn);
        right.stop(std::max(0.0, deadline - now_s()), warn);
        running.reset();
        sync_timer();
    }

    void request_stop() {
        ending = true;
        left.request_stop();
        right.request_stop();
    }

    void sync_timer() {
        const bool high = left.started() || right.started();
        if (high == timer_high) return;
        timer_high = high;
        if (deps.timer_resolution) deps.timer_resolution(high);
    }

    void apply() {
        if (paused || ending) return;
        follow_rebinds();
        if (mode == "bigscreen") fields.right = fields.left;
        const Sources wanted = sources_of(fields, labels);
        const bool has_left = has_source(wanted.first), has_right = has_source(wanted.second);
        const bool both = has_left == has_right;
        const int single_eye = both ? 0 : has_left ? 1 : 2;
        const EyeId display = both ? EyeId::Both : has_left ? EyeId::Left : EyeId::Right;

        const ConfigPtr config = store.get();
        const bool changed = config->left_eye.capture_source != wanted.first || config->right_eye.capture_source != wanted.second ||
                             config->settings.tracker_single_eye != single_eye || config->eye_display_id != display;
        if (changed) {
            store.edit([&](Config& change) {
                change.left_eye.capture_source = wanted.first;
                change.right_eye.capture_source = wanted.second;
                change.settings.tracker_single_eye = single_eye;
                change.eye_display_id = display;
            });
        }
        if (running != wanted) stop_eyes(kStopWaitS, false);
        running = wanted;
        // Eyes that already run, or wait for an old thread, are left alone
        if (has_right) right.start();
        if (has_left && wanted.first == wanted.second) left.start_shared(right);
        else if (has_left) left.start();
        if (cropping) eye(*cropping).set_roi_mode(true);  // stopping the eyes took the queue off the camera
        sync_timer();
        if (changed) store.save();
    }

    void pause() {
        logger.info("Run in background: no VR game running, cameras off until one starts");
        paused = true;
        stop_eyes(kStopWaitS, false);
    }

    // ---- Source fields

    // A webcam came back at another address: its field and the configuration follow, and its eye goes on
    void follow_rebinds() {
        for (EyeRuntime* eye : {&right, &left}) {
            if (!eye->take_uvc_rebind()) continue;
            const EyeId id = eye->eye_id();
            const std::string source = source_text(store.get()->eye(id).capture_source);
            if (source.empty()) continue;
            const bool on_these = running == sources_of(fields, labels);
            const ReboundEyes moved = rebind_fields(fields, labels, id, source);
            store.edit([&](Config& change) {
                if (moved.left) change.left_eye.capture_source = source;
                if (moved.right) change.right_eye.capture_source = source;
            });
            if (on_these) running = sources_of(fields, labels);
            save_soon();
            logger.info("Persisted auto-rebound capture source for {}: {}", static_cast<int>(id), source);
        }
    }

    void show_found(const ScanResults& found) {
        SourceList list = build_source_list(found, labels, psvr2_labels);
        for (std::string* field : {&fields.left, &fields.right}) {
            const std::string* source = labels.source_of(*field);
            const std::string* label = list.map.label_of(source ? *source : *field);
            if (label) *field = *label;
            // A camera that was not found again: its name alone would be taken for an address
            else if (source && !list.map.source_of(*field)) *field = std::string(*source);
        }
        labels = std::move(list.map);
        choices = std::move(list.choices);
    }

    void show_sources(const CaptureSource& left_source, const CaptureSource& right_source) {
        const auto text = [&](const CaptureSource& source) {
            const std::string plain = source_text(source);
            const std::string* label = labels.label_of(plain);
            return label ? *label : plain;
        };
        fields = {text(left_source), text(right_source)};
    }

    // ---- Setup mode

    // True when that changed the fields
    bool enter_mode(std::string_view wanted) {
        mode = wanted;
        SourceFields kept = fields_for_mode(mode, fields, labels);
        const bool changed = kept != fields;
        fields = std::move(kept);
        const ConfigPtr config = store.get();
        if (config->settings.gui_setup_mode != mode) {
            store.edit([&](Config& change) { change.settings.gui_setup_mode = mode; });
            store.save();
        }
        if (!config->settings.gui_model_variant_user_set) use_model_variant(mode == "bigscreen" ? "BSB" : "ETVR");
        return changed;
    }

    // Listeners hear of a new one
    void use_model_variant(std::string_view variant) {
        if (store.get()->settings.gui_model_variant == variant) return;
        store.update({{"gui_model_variant", variant}});
        store.save();
    }

    void save_soon() { save_at = deps.clock() + kSaveDelayS; }
    void flush_save() {
        if (std::exchange(save_at, std::nullopt)) store.save();
    }

    ConfigStore& store;
    const TrackingControllerDeps deps;
    EyeRuntime right, left;  // the left one may use the right one's camera
    const SourceMap psvr2_labels;

    std::string mode;
    SourceFields fields;
    SourceMap labels;
    std::vector<std::string> choices;  // of the last scan
    std::optional<Sources> running;    // what the eyes were started for
    std::optional<EyeId> cropping;
    std::optional<double> save_at;
    bool timer_high = false;
    bool ending = false;

    bool paused;
    TrackingGate gate;
    std::string game;
    double background_next = 0.0;

    SourceScanner scanner;  // last: its results use the rest
};

TrackingController::TrackingController(ConfigStore& store, OscQueue& osc, TrackingControllerDeps deps, bool start_paused)
    : impl_(std::make_unique<Impl>(store, osc, std::move(deps), start_paused)) {}
TrackingController::~TrackingController() = default;

void TrackingController::tick() {
    impl_->follow_rebinds();
    impl_->sync_timer();  // an eye that waited for an old thread may run by now
    if (impl_->save_at && impl_->deps.clock() >= *impl_->save_at) flush_save();
    // NEXT takes the whole picture
    if (!next_selected(impl_->store.get()->settings)) return;
    if (impl_->cropping) set_cropping(std::nullopt);
    // Only LEAP's frames would end its on-screen calibration
    if (calibration_running()) stop_calibration();
}

// ---- The eyes

EyeRuntime& TrackingController::eye(EyeId id) { return impl_->eye(id); }
bool TrackingController::any_started() const { return impl_->right.started() || impl_->left.started(); }
std::vector<EyeRuntime*> TrackingController::started_eyes() { return impl_->started(); }

std::vector<CalibrationEye*> TrackingController::calibration_eyes() {
    std::vector<CalibrationEye*> out;
    for (EyeRuntime* eye : impl_->started()) out.push_back(&eye->processor());
    return out;
}

void TrackingController::set_cropping(std::optional<EyeId> eye) {
    impl_->cropping = eye;
    for (EyeRuntime* one : {&impl_->right, &impl_->left}) one->set_roi_mode(eye == one->eye_id());
}

std::optional<EyeId> TrackingController::cropping() const { return impl_->cropping; }

void TrackingController::save_soon() { impl_->save_soon(); }
void TrackingController::flush_save() { impl_->flush_save(); }

// ---- Source fields

const SourceFields& TrackingController::fields() const { return impl_->fields; }
const SourceMap& TrackingController::source_labels() const { return impl_->labels; }
const CameraDeps& TrackingController::camera_deps() const { return impl_->deps.eye.camera; }

void TrackingController::set_field(EyeId eye, std::string text) {
    (eye == EyeId::Left ? impl_->fields.left : impl_->fields.right) = std::move(text);
}

std::vector<std::string> TrackingController::source_choices() const {
    std::vector<std::string> out{""};
    const auto psvr2 = psvr2::dropdown_labels(impl_->store.get()->settings, impl_->deps.psvr2_supported);
    out.insert(out.end(), psvr2.begin(), psvr2.end());
    out.insert(out.end(), impl_->choices.begin(), impl_->choices.end());
    return out;
}

void TrackingController::scan(ScanUpdate on_update) {
    const ConfigPtr config = impl_->store.get();
    std::vector<CaptureSource> skip{config->left_eye.capture_source, config->right_eye.capture_source};
    if (config->face_camera) skip.push_back(config->face_camera->capture_source);
    impl_->scanner.start(std::move(skip),
                         [impl = impl_.get(), on_update = std::move(on_update)](const ScanResults& found, bool superseded) {
                             if (!superseded) impl->show_found(found);
                             if (on_update && (!superseded || found.complete())) on_update(impl->labels, found.complete());
                         });
}

void TrackingController::apply_sources() { impl_->apply(); }

void TrackingController::set_sources(const CaptureSource& left, const CaptureSource& right) {
    impl_->show_sources(left, right);
    impl_->apply();
}

// ---- Setup mode

const std::string& TrackingController::setup_mode() const { return impl_->mode; }

void TrackingController::set_setup_mode(std::string_view mode) {
    if (impl_->enter_mode(mode)) impl_->apply();
}

std::string TrackingController::headset() const {
    const std::string& variant = impl_->store.get()->settings.gui_model_variant;
    const bool psvr = ascii::equals(std::string_view(variant).substr(0, 4), "psvr");
    return impl_->mode == "bigscreen" && psvr ? "psvr" : impl_->mode;
}

void TrackingController::choose_headset(std::string_view headset) {
    const std::string_view mode = app_mode(headset);
    if (impl_->mode != mode) set_setup_mode(mode);
    const std::string_view variant = headset_model_variant(headset);
    impl_->store.edit([&](Config& change) {
        if (mode == "bigscreen") {
            for (CameraConfig* camera : {&change.left_eye, &change.right_eye}) {
                camera->rotation_angle = 0;
                camera->next_flip_h = false;
            }
        }
        if (!variant.empty()) change.settings.gui_model_variant_user_set = headset == "psvr";
    });
    if (!variant.empty()) impl_->use_model_variant(variant);
    impl_->store.save();
}

std::vector<std::string_view> TrackingController::headsets() const {
    std::vector<std::string_view> out{"etvr", "bigscreen", "psvr"};
    if (impl_->deps.steam_frame) out.push_back("frame");
    return out;
}

void TrackingController::finish_setup() {
    impl_->store.edit([](Config& change) { change.settings.gui_setup_wizard_done = true; });
    impl_->store.save();
    if (psvr2::wants_autofill(*impl_->store.get(), impl_->deps.psvr2_supported))
        set_sources(std::string(psvr2::kSource), std::string(psvr2::kSource));
}

// ---- Run in background

bool TrackingController::background_tick(bool window_visible, const std::function<std::string()>& running_game, bool force) {
    const double now = impl_->deps.clock();
    if (!force && now < impl_->background_next) return false;
    impl_->background_next = now + kBackgroundCheckIntervalS;
    const bool enabled = impl_->store.get()->settings.gui_background_mode;
    impl_->game = enabled && running_game ? running_game() : "";
    const bool wanted = impl_->gate.update(enabled, window_visible, !impl_->game.empty(), now);
    if (wanted && impl_->paused) {
        if (!impl_->game.empty()) logger.info("Run in background: {} is running, tracking", impl_->game);
        impl_->paused = false;
        impl_->apply();
    } else if (!wanted && !impl_->paused) {
        impl_->pause();
    }
    return true;
}

bool TrackingController::paused() const { return impl_->paused; }

std::string TrackingController::background_status() const {
    if (impl_->paused) return tr("background.waiting");
    if (!impl_->game.empty()) return tr("background.tracking_game", {{"name", impl_->game}});
    return tr("background.tracking");
}

// ---- Calibration

bool TrackingController::recenter_available() const {
    const std::vector<EyeRuntime*> started = impl_->started();
    if (started.empty()) return true;
    if (std::any_of(started.begin(), started.end(), [](const EyeRuntime* eye) { return eye->calibrating(); })) return false;
    const ConfigPtr config = impl_->store.get();
    return next_selected(config->settings) || std::any_of(started.begin(), started.end(), [&](const EyeRuntime* eye) {
               return !is_quest_source(config->eye(eye->eye_id()).capture_source);
           });
}

void TrackingController::press_recenter() {
    const std::vector<EyeRuntime*> started = impl_->started();
    if (started.empty()) calibration_state::notify_user("status.no_camera");
    else if (recenter_available()) started.front()->recenter_eyes();  // every running eye answers it
}

bool TrackingController::calibration_running() const {
    return impl_->right.processor().calibration_running() || impl_->left.processor().calibration_running();
}

void TrackingController::start_calibration() {
    for (EyeRuntime* eye : impl_->started()) eye->recalibrate_eyes();
}

void TrackingController::stop_calibration() {
    impl_->right.processor().stop_calibration();
    impl_->left.processor().stop_calibration();
}

// ---- App exit

void TrackingController::request_stop() { impl_->request_stop(); }

void TrackingController::stop(double timeout_s) {
    request_stop();
    flush_save();
    impl_->stop_eyes(timeout_s, true);
}

}  // namespace etvr
