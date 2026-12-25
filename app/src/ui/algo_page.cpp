#include "ui/algo_page.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/runtime_state.hpp"
#include "next/next_eye_coupling.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_model.hpp"
#include "ui/eyelid_tuning.hpp"
#include "ui/output_visualizer.hpp"

namespace etvr {

using settings::SettingsForm;

namespace {

constexpr float kPictureMax = 170, kLowPictureMax = 110, kPictureGap = 14, kEntryWidth = 80;
constexpr float kLowWindow = 600;  // below this height the pictures are small, so that the button under them shows
constexpr float kColumnGap = 32;  // between the left and the right half
constexpr float kPageEdges = 86;  // from the window's sides to a section's content, together
constexpr float kPlotShare = 0.66f;  // of the output's width is the gaze plot, the rest its bars
constexpr float kPreviewHz = 30, kLidBarHz = 15;
constexpr double kRedoFlashS = 1.2;

struct TrackerChoice {
    const char* key;
    const char* label;
    const char* tip;
};
// In the order they win when a settings file has several on
constexpr std::array<TrackerChoice, 5> kTrackers{{
    {"gui_NEXT", "NEXT", "algo_tracking.next_tip"},
    {"gui_LEAP", "LEAP", "algo_tracking.leap_tip"},
    {"gui_DADDY", "DADDY", "algo_tracking.daddy_tip"},
    {"gui_AHRAC", "AHRAC", "algo_tracking.ahrac_tip"},
    {"gui_RANSAC3D", "RANSAC 3D", "algo_tracking.ransac3d_tip"},
}};
constexpr int kNext = 0, kLeap = 1;

int selected_tracker(SettingsForm& form) {
    for (size_t i = 0; i < kTrackers.size(); i++)
        if (form.get<bool>(kTrackers[i].key)) return static_cast<int>(i);
    return kNext;
}
void select_tracker(SettingsForm& form, int tracker) {
    for (size_t i = 0; i < kTrackers.size(); i++) form.set(kTrackers[i].key, static_cast<int>(i) == tracker);
}

template <size_t N>
int index_of(const std::array<std::string_view, N>& keys, std::string_view key, std::string_view fallback) {
    auto it = std::find(keys.begin(), keys.end(), key);
    if (it == keys.end()) it = std::find(keys.begin(), keys.end(), fallback);
    return static_cast<int>(it - keys.begin());
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
    return out;
}
std::string upper(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c;
    return out;
}

int headset_of(SettingsForm& form) {
    return index_of(kHmdTypes, split_variant(form.get<std::string>("gui_model_variant")).hmd, kHmdTypes[0]);
}
int model_size_of(SettingsForm& form) {
    std::string size = form.get<std::string>("gui_model_size");
    if (size.empty()) size = split_variant(form.get<std::string>("gui_model_variant")).size;  // as older releases stored it
    return index_of(kModelSizes, upper(size), kDefaultModelSize);
}
int gaze_mode_of(SettingsForm& form) { return index_of(kGazeModes, lower(form.get<std::string>("gui_NEXT_gaze_mode")), "fused"); }
int dominant_eye_of(SettingsForm& form) {
    return index_of(kDominantEyes, lower(form.get<std::string>("gui_NEXT_dominant_eye")), "left");
}

std::string name(std::string_view key) { return std::string(key); }

// What the page shows is what it stores, also for values from an older or edited settings file
void store_as_shown(SettingsForm& form) {
    select_tracker(form, selected_tracker(form));
    form.set("gui_model_size", name(kModelSizes[static_cast<size_t>(model_size_of(form))]));
    form.set("gui_model_variant", name(kHmdTypes[static_cast<size_t>(headset_of(form))]));
    form.set("gui_NEXT_gaze_mode", name(kGazeModes[static_cast<size_t>(gaze_mode_of(form))]));
    form.set("gui_NEXT_dominant_eye", name(kDominantEyes[static_cast<size_t>(dominant_eye_of(form))]));
    for (const char* key : {"gui_gaze_scale_x", "gui_gaze_scale_y"})
        form.set(key, std::round(std::clamp(form.get<double>(key), 0.0, 2.0) * 100) / 100);
    form.set("leap_calibration_duration", form.get<int>("calibration_duration"));  // one field for both
}

const std::string& eye_name(EyeId eye) { return tr(eye == EyeId::Left ? "algo_widget.left_eye" : "algo_widget.right_eye"); }

}  // namespace

// ---- The page

AlgoPage::AlgoPage(AppContext app, TrackingController& tracking, OverlayRuns& runs, settings::Restart restart)
    : app_(app),
      tracking_(tracking),
      runs_(runs),
      form_(app.config),
      restart_(restart ? std::move(restart) : settings::restart_with(app.navigator)) {}

const std::string& AlgoPage::title() const { return tr("nav.algo"); }

PageStyle AlgoPage::style() const { return {.icon = icons::kConfig, .refresh_hz = tracking_.any_started() ? kPreviewHz : 2}; }

void AlgoPage::on_show() { store_as_shown(form_); }

void AlgoPage::frame(cui_ctx* ctx) {
    const auto page = settings::page(ctx, "page");
    tracking_section(ctx);
    if (selected_tracker(form_) == kLeap) blink_section(ctx);
    preview_section(ctx);
}

void AlgoPage::bottom_row(cui_ctx* ctx) { settings::bottom_buttons(ctx, app_, "algo_advanced", restart_); }

void AlgoPage::tracking_section(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_tracking_algo"));
    const auto body = settings::body(ctx, 18);
    settings::stepper(ctx, form_, "gui_max_tracking_speed", tr("algo_tracking.max_tracking_speed"), 1, 200,
                      {.tooltip = tr("algo_tracking.max_tracking_speed_tip")});
    if (selected_tracker(form_) == kNext) next_options(ctx);
}

void AlgoPage::next_options(cui_ctx* ctx) {
    // Each option is a label over its control, two side by side
    const auto option = [&] { return ui::column(ctx, {.width = CUI_FILL, .gap = 8}); };
    const auto select = [&](const char* id, const char* label, const char* tip, const std::vector<std::string>& items, int& index) {
        const auto cell = option();
        ui::text(ctx, tr(label), {.tooltip = tr(tip)});
        return ui::select(ctx, id, items, index, {.width = CUI_FILL, .tooltip = tr(tip)});
    };
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = kColumnGap, .align = CUI_ALIGN_START});
        int mode = gaze_mode_of(form_);
        std::vector<std::string> modes, eyes;
        for (const std::string_view key : kGazeModes) modes.push_back(tr("algo_tracking.next_gaze_mode_" + name(key)));
        if (select("gaze mode", "algo_tracking.next_gaze_mode", "algo_tracking.next_gaze_mode_tip", modes, mode))
            form_.set("gui_NEXT_gaze_mode", name(kGazeModes[static_cast<size_t>(mode)]));
        int eye = dominant_eye_of(form_);
        for (const std::string_view key : kDominantEyes) eyes.push_back(tr("algo_tracking.next_dominant_eye_" + name(key)));
        if (select("dominant eye", "algo_tracking.next_dominant_eye", "algo_tracking.next_dominant_eye_tip", eyes, eye))
            form_.set("gui_NEXT_dominant_eye", name(kDominantEyes[static_cast<size_t>(eye)]));
    }
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = kColumnGap, .align = CUI_ALIGN_START});
    static const std::vector<std::string> kHeadsets{"ETVR", "BSB", "PSVR/TOBII"};  // of kHmdTypes
    int headset = headset_of(form_);
    if (select("headset", "algo_tracking.headset", "algo_tracking.headset_tip", kHeadsets, headset)) {
        form_.set("gui_model_variant", name(kHmdTypes[static_cast<size_t>(headset)]));
        // From now on a change of the setup mode leaves it alone
        if (!app_.config.get()->settings.gui_model_variant_user_set)
            app_.config.edit([](Config& config) { config.settings.gui_model_variant_user_set = true; }, true);
    }

    const std::string& tip = tr("algo_tracking.model_size_tip");
    const auto cell = option();
    const int size = model_size_of(form_);
    {
        const auto label = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
        ui::text(ctx, tr("algo_tracking.model_size"), {.tooltip = tip});
        ui::text(ctx, tr("algo_tracking.model_size_" + lower(kModelSizes[static_cast<size_t>(size)])),
                 {.color = CUI_COLOR_ACCENT, .bold = true});
    }
    // One notch per size, lightest on the left and the best (most compute) on the right
    const auto control = ui::column(ctx, {.width = CUI_FILL, .gap = 2});
    float notch = static_cast<float>(size);
    if (ui::slider(ctx, "model size", notch, 0, static_cast<float>(kModelSizes.size() - 1), {.step = 1, .format = nullptr, .tooltip = tip}))
        form_.set("gui_model_size", name(kModelSizes[static_cast<size_t>(std::lround(notch))]));
    const auto ends = ui::row(ctx, {.width = CUI_FILL, .gap = 8});
    ui::muted(ctx, tr("algo_tracking.model_size_lightest"));
    ui::spacer(ctx);
    ui::muted(ctx, tr("algo_tracking.model_size_best"));
}

void AlgoPage::blink_section(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_blink"));
    const double left = redo_until_ - now_s();
    const bool restarting = left > 0;
    if (restarting) cui_request_wakeup(ctx, static_cast<float>(left) + 0.01f);
    if (!ui::button(ctx, tr(restarting ? "algo_blink.restarting" : "algo_blink.redo_eyelid_calib"),
                    {.enabled = !restarting, .id = "redo", .tooltip = tr("algo_blink.redo_eyelid_calib_tip")}))
        return;
    redo_until_ = now_s() + kRedoFlashS;
    app_.config.edit(
        [](Config& config) {
            for (CameraConfig* eye : {&config.left_eye, &config.right_eye, &config.bsb2e}) {
                eye->leap_calib_request_seq++;  // LEAP starts its sampling again on the next frame
                eye->leap_calibrated = false;
                eye->leap_calibration_percentile_90 = 0;
                eye->leap_calibration_percentile_2 = 0;
            }
        },
        true);
}

void AlgoPage::preview_section(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("algo_widget.eye_preview"));
    const auto body = settings::body(ctx, 16);
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = kColumnGap, .align = CUI_ALIGN_START});
        for (EyeView& eye : eyes_) eye_preview(ctx, eye);
    }
    // The output gaze live in the headset, over a reference dot
    const bool running = runs_.gaze_preview_running();
    if (ui::button(ctx, tr(running ? "tracking.stop_preview" : "tracking.preview_btn"),
                   {.id = "preview", .tooltip = tr("tracking.preview_btn_tip")})) {
        if (running)
            runs_.stop_gaze_preview();
        else
            runs_.start_gaze_preview(true);
    }
}

void AlgoPage::eye_preview(cui_ctx* ctx, EyeView& eye) {
    EyeRuntime& runtime = tracking_.eye(eye.id);
    if (std::optional<EyePreview> newest = runtime.take_preview()) {
        eye.shown = std::move(newest);
        eye.version++;
    }
    if (!runtime.readout().show_output) eye.shown.reset();

    const auto id = ui::id_scope(ctx, static_cast<int>(eye.id));
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 10});
    ui::text(ctx, eye_name(eye.id), {.bold = true});
    const auto row = ui::row(ctx, {.gap = kPictureGap});
    // As large as half of the row allows, with the gaze plot as high as the picture
    const cui_vec2 window = cui_viewport_size(ctx);
    const float half = (std::min(window.x - kPageEdges, settings::kBodyWidth) - kColumnGap) / 2;
    const float size = std::min(std::floor((half - kPictureGap) / (1 + 1 / kPlotShare)), window.y < kLowWindow ? kLowPictureMax : kPictureMax);
    {
        const auto picture = ui::stack(ctx, {.width = CUI_PX(size), .height = CUI_PX(size), .bg = theme::colors(ctx).surface});
        if (eye.shown) ui::image(ctx, "picture", eye.shown->picture, eye.version, {.width = size, .height = size});
    }
    ui::output_visualizer(ctx, "output", eye.shown ? &eye.shown->info : nullptr, std::floor(size / kPlotShare));
}

// ---- Its advanced settings

AlgoAdvancedPage::AlgoAdvancedPage(AppContext app, TrackingController& tracking, settings::Restart restart)
    : AdvancedPage(app, "algo", "algo_widget.advanced_popup_title", std::move(restart)),
      tracking_(tracking),
      crop_(app.config, [&tracking](EyeId id) {
          EyeRuntime& eye = tracking.eye(id);
          const bool connected = eye.started() && eye.camera_state() == CameraState::Connected;
          return connected ? eye.processor().raw_frame() : cv::Mat{};
      }) {}

PageStyle AlgoAdvancedPage::style() const {
    PageStyle style = AdvancedPage::style();
    if (acknowledged()) style.refresh_hz = tracking_.any_started() ? kLidBarHz : 2;
    return style;
}

void AlgoAdvancedPage::on_hide() {
    AdvancedPage::on_hide();
    crop_.cancel_drag();
}

void AlgoAdvancedPage::content(cui_ctx* ctx) {
    tracking_section(ctx);
    blink_section(ctx);
    {
        const auto box = settings::section(ctx, tr("settings_base.section_next_crop"));
        const auto body = settings::body(ctx, 14);
        crop_.frame(ctx);
    }
    ransac_section(ctx);
}

void AlgoAdvancedPage::tracking_section(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_tracking_algo"));
    const auto body = settings::body(ctx, 18);
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 24, .wrap = true});
        int tracker = selected_tracker(form_);
        for (size_t i = 0; i < kTrackers.size(); i++)
            if (ui::radio(ctx, kTrackers[i].label, tracker, static_cast<int>(i), {.tooltip = tr(kTrackers[i].tip)}))
                select_tracker(form_, tracker);
    }
    {
        const auto sliders = ui::column(ctx, {.width = CUI_FILL, .gap = 10});
        const float label_width = settings::widest(ctx, {tr("algo_tracking.gaze_scale_x"), tr("algo_tracking.gaze_scale_y"),
                                                         tr("algo_tracking.next_lid_sync"), tr("algo_tracking.next_brow_sync")});
        const std::string& off = tr("algo_tracking.next_sync_off");
        const float value_width = std::max(38.0f, settings::widest(ctx, {off}));
        for (const auto& [key, label] :
             {std::pair{"gui_gaze_scale_x", "algo_tracking.gaze_scale_x"}, std::pair{"gui_gaze_scale_y", "algo_tracking.gaze_scale_y"}})
            settings::stepper(ctx, form_, key, tr(label), 0, 2,
                              {.step = 0.01f, .format = "%.2f", .label_width = label_width, .value_width = value_width,
                               .tooltip = tr("algo_tracking.gaze_scale_tip")});
        for (const auto& [key, label, tip] :
             {std::array{"gui_NEXT_lid_sync", "algo_tracking.next_lid_sync", "algo_tracking.next_lid_sync_tip"},
              std::array{"gui_NEXT_brow_sync", "algo_tracking.next_brow_sync", "algo_tracking.next_brow_sync_tip"}})
            settings::stepper(ctx, form_, key, tr(label), 0, static_cast<float>(kSyncMax),
                              {.bump = 5, .zero = off, .label_width = label_width, .value_width = value_width, .tooltip = tr(tip)});
    }
    // NEXT options few people need
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 24, .wrap = true});
    form_.checkbox(ctx, "gui_NEXT_calib_lids_brows", tr("algo_tracking.next_calib_lids_brows"),
                   {.tooltip = tr("algo_tracking.next_calib_lids_brows_tip")});
    form_.checkbox(ctx, "gui_NEXT_squint_y_hold", tr("algo_tracking.next_squint_y_hold"),
                   {.tooltip = tr("algo_tracking.next_squint_y_hold_tip")});
}

namespace {

struct LidFields {
    const char *close, *widen;
    double Settings::*close_field;
    double Settings::*widen_field;
};
constexpr LidFields kLeftLid{"leap_lid_close_threshold_left", "leap_lid_widen_threshold_left", &Settings::leap_lid_close_threshold_left,
                             &Settings::leap_lid_widen_threshold_left};
constexpr LidFields kRightLid{"leap_lid_close_threshold_right", "leap_lid_widen_threshold_right",
                              &Settings::leap_lid_close_threshold_right, &Settings::leap_lid_widen_threshold_right};

// Into the configuration at once, so that the eyelids answer while the user tunes
void set_lid(SettingsForm& form, const char* key, double Settings::*field, double value) {
    form.set_live(key, value, [&](Settings& settings) { settings.*field = value; });
}

void lid_entry(cui_ctx* ctx, SettingsForm& form, const char* key, double Settings::*field, const char* label, const char* tip) {
    const auto id = ui::id_scope(ctx, key);
    const auto row = ui::field(ctx, tr(label), {.tooltip = tr(tip)});
    form.entry(ctx, key, settings::parse_float, {.width = CUI_PX(64)},
               {.live = [field](Settings& settings, const Json& value) { settings.*field = value.get<double>(); }, .format = "%.2f"});
    const auto bump = [&](double by) { set_lid(form, key, field, std::round((form.get<double>(key) + by) * 100) / 100); };
    const auto buttons = ui::row(ctx, {.gap = 4});
    if (ui::icon_button(ctx, "less", CUI_ICON_MINUS, {.small = true})) bump(-0.05);
    if (ui::icon_button(ctx, "more", CUI_ICON_PLUS, {.small = true})) bump(0.05);
}

}  // namespace

void AlgoAdvancedPage::eyelid_column(cui_ctx* ctx, EyeId eye) {
    const auto id = ui::id_scope(ctx, static_cast<int>(eye));
    const LidFields& lid = eye == EyeId::Left ? kLeftLid : kRightLid;
    const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 10});
    ui::text(ctx, tr(eye == EyeId::Left ? "algo_blink.left_eye" : "algo_blink.right_eye"), {.bold = true});
    lid_entry(ctx, form_, lid.close, lid.close_field, "algo_blink.blink_point", "algo_blink.blink_point_tip");
    lid_entry(ctx, form_, lid.widen, lid.widen_field, "algo_blink.wide_eye_point", "algo_blink.wide_eye_point_tip");
    LidPoints points{form_.get<double>(lid.close), form_.get<double>(lid.widen)};
    if (eyelid_bar(ctx, "bar", points, runtime_state::get_value(eye == EyeId::Left ? "raw_lid_1" : "raw_lid_0"))) {
        set_lid(form_, lid.close, lid.close_field, points.close);
        set_lid(form_, lid.widen, lid.widen_field, points.widen);
    }
}

void AlgoAdvancedPage::blink_section(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_blink"));
    const auto body = settings::body(ctx, 14);
    // The pupil trackers have no eyelids of their own
    if (const int tracker = selected_tracker(form_); tracker != kNext && tracker != kLeap)
        form_.checkbox(ctx, "gui_NEXT_lid", tr("algo_blink.next_lid"), {.tooltip = tr("algo_blink.next_lid_tip")});

    ui::text(ctx, tr("algo_blink.advanced_heading"), {.bold = true});
    {
        const auto columns = ui::row(ctx, {.width = CUI_FILL, .gap = kColumnGap});
        {
            const auto cell = ui::column(ctx, {.width = CUI_FILL});
            const auto field = ui::field(ctx, tr("algo_blink.calibration_duration"), {.tooltip = tr("algo_blink.calibration_duration_tip")});
            if (form_.entry(ctx, "calibration_duration", settings::parse_int, {.width = CUI_PX(kEntryWidth)}).changed)
                form_.set("leap_calibration_duration", form_.value("calibration_duration"));
        }
        const auto cell = ui::column(ctx, {.width = CUI_FILL});
        const auto field = ui::field(ctx, tr("algo_blink.min_blink_size"), {.tooltip = tr("algo_blink.min_blink_size_tip")});
        form_.entry(ctx, "leap_lid_min_calibration_span", settings::parse_float, {.width = CUI_PX(kEntryWidth)});
    }
    ui::separator(ctx);
    ui::text(ctx, tr("algo_blink.manual_tuning"), {.bold = true});
    ui::muted(ctx, tr("algo_blink.hint"));
    {
        const auto columns = ui::row(ctx, {.width = CUI_FILL, .gap = kColumnGap, .align = CUI_ALIGN_START});
        eyelid_column(ctx, EyeId::Left);
        eyelid_column(ctx, EyeId::Right);
    }
    if (ui::button(ctx, tr("algo_blink.reset_defaults"), {.id = "reset lids"}))
        for (const LidFields& lid : {kLeftLid, kRightLid}) {
            set_lid(form_, lid.close, lid.close_field, kDefaultLidCloseThreshold);
            set_lid(form_, lid.widen, lid.widen_field, kDefaultLidWidenThreshold);
        }
}

void AlgoAdvancedPage::ransac_section(cui_ctx* ctx) {
    const auto box = settings::section(ctx, tr("settings_base.section_algo_advanced"));
    const auto body = settings::body(ctx, 12);
    form_.checkbox(ctx, "gui_pupil_dilation", tr("algo_advanced.ellipse_pupil_dilation"));
    settings::stepper(ctx, form_, "gui_thresh_add", tr("algo_advanced.ransac_thresh_add"), 1, 50);
}

void AlgoAdvancedPage::footer(cui_ctx* ctx) {
    // Beside Open Logs: Smart Calib runs are kept in the log folder
    form_.checkbox(ctx, "gui_NEXT_smartcal_recording", tr("algo_tracking.next_smartcal_recording"),
                   {.tooltip = tr("algo_tracking.next_smartcal_recording_tip")});
}

}  // namespace etvr
