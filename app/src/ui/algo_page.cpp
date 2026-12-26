#include "ui/algo_page.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

#include "core/ascii.hpp"
#include "core/i18n.hpp"
#include "next/next_eye_gaze.hpp"
#include "next/next_model.hpp"
#include "ui/output_visualizer.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/settings_outputs.hpp"

namespace etvr {
namespace {

using settings::SettingsForm;

template <size_t N>
int index_of(const std::array<std::string_view, N>& keys, std::string_view key, std::string_view fallback) {
    auto it = std::find(keys.begin(), keys.end(), key);
    if (it == keys.end()) it = std::find(keys.begin(), keys.end(), fallback);
    return static_cast<int>(it - keys.begin());
}

int headset_of(SettingsForm& form) {
    return index_of(kHmdTypes, split_variant(form.get<std::string>("gui_model_variant")).hmd, kHmdTypes[0]);
}
int model_size_of(SettingsForm& form) {
    std::string size = form.get<std::string>("gui_model_size");
    if (size.empty()) size = split_variant(form.get<std::string>("gui_model_variant")).size;  // as older releases stored it
    return index_of(kModelSizes, ascii::upper(size), kDefaultModelSize);
}
int gaze_mode_of(SettingsForm& form) { return index_of(kGazeModes, ascii::lower(form.get<std::string>("gui_NEXT_gaze_mode")), "fused"); }
int dominant_eye_of(SettingsForm& form) {
    return index_of(kDominantEyes, ascii::lower(form.get<std::string>("gui_NEXT_dominant_eye")), "left");
}

std::string name(std::string_view key) { return std::string(key); }

// What the page shows is what it stores, also for values from an older or edited settings file
void store_as_shown(SettingsForm& form) {
    const bool next = form.get<bool>("gui_NEXT") || !form.get<bool>("gui_LEAP");
    form.set("gui_NEXT", next);
    form.set("gui_LEAP", !next);
    form.set("gui_model_size", name(kModelSizes[static_cast<size_t>(model_size_of(form))]));
    form.set("gui_model_variant", name(kHmdTypes[static_cast<size_t>(headset_of(form))]));
    form.set("gui_NEXT_gaze_mode", name(kGazeModes[static_cast<size_t>(gaze_mode_of(form))]));
    form.set("gui_NEXT_dominant_eye", name(kDominantEyes[static_cast<size_t>(dominant_eye_of(form))]));
    for (const char* key : {"gui_gaze_scale_x", "gui_gaze_scale_y"})
        form.set(key, std::round(std::clamp(form.get<double>(key), 0.0, 2.0) * 100) / 100);
    form.set("leap_calibration_duration", form.get<int>("calibration_duration"));  // one field for both
}

}  // namespace

AlgoPage::AlgoPage(AppContext app, TrackingController& tracking, OverlayRuns& runs, SettingsAdvancedPage& advanced)
    : tracking_(tracking), runs_(runs), advanced_(advanced), form_(app.config),
      eyes_{EyePanel(EyeId::Left, app.config, tracking), EyePanel(EyeId::Right, app.config, tracking)} {}

const std::string& AlgoPage::title() const { return tr("nav.algo"); }

PageStyle AlgoPage::style() const {
    return {.icon = icons::kConfig, .refresh_hz = live_ && tracking_.any_started() ? 30.0f : 0.0f};
}

void AlgoPage::on_show() { store_as_shown(form_); }

void AlgoPage::frame(cui_ctx* ctx) {
    live_ = cui_window_focused(ctx);
    const auto page = settings::page(ctx, "page");
    const bool next = form_.get<bool>("gui_NEXT");
    {
        const auto box = settings::section(ctx, tr("settings_base.section_tracking_algo"), 18);
        if (next) next_options(ctx);
        const float width = std::max(118.0f, settings::widest(ctx, {tr("preferences.rate"), tr("settings_base.section_oneeuro")}));
        settings::stepper(ctx, form_, "gui_max_tracking_speed", tr("preferences.rate"), 1, 200,
                          {.label_width = width, .tooltip = tr("algo_tracking.max_tracking_speed_tip")});
        if (form_.get<bool>("gui_one_euro_manual")) {
            const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10});
            ui::text(ctx, tr("settings_base.section_oneeuro"), {.width = CUI_PX(width)});
            if (ui::button(ctx, tr("preferences.manual"), {.icon = CUI_ICON_SLIDERS_HORIZONTAL, .id = "manual",
                                                         .tooltip = tr("preferences.manual_tip")}))
                advanced_.open(SettingsAdvancedPage::Group::Tracking);
        } else if (settings::stepper(ctx, form_, "gui_smoothing_intensity", tr("settings_base.section_oneeuro"), 0, 100,
                                     {.label_width = width, .tooltip = tr("oneeuro.smoothing_intensity_tip")})) {
            settings::derive_one_euro(form_);
        }
    }
    preview_section(ctx, next);
}

void AlgoPage::bottom_row(cui_ctx* ctx) { advanced_.open_button(ctx); }

void AlgoPage::next_options(cui_ctx* ctx) {
    const auto select = [&](const char* id, const char* label, const char* tip, const std::vector<std::string>& items, int& index) {
        const auto cell = settings::option(ctx, tr(label), tr(tip));
        return ui::select(ctx, id, items, index, {.tooltip = tr(tip)});
    };
    bool fused = true;
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = settings::short_window(ctx) ? 12.0f : 20.0f, .align = CUI_ALIGN_START});
        static const std::vector<std::string> kHeadsets{"ETVR", "BSB", "PSVR/TOBII"};
        int headset = headset_of(form_);
        if (select("headset", "algo_tracking.headset", "algo_tracking.headset_tip", kHeadsets, headset)) {
            form_.set("gui_model_variant", name(kHmdTypes[static_cast<size_t>(headset)]));
            form_.set("gui_model_variant_user_set", true);
        }
        int size = model_size_of(form_);
        std::vector<std::string> sizes;
        for (const auto key : kModelSizes) sizes.push_back(tr("algo_tracking.model_size_" + ascii::lower(key)));
        if (select("model size", "algo_tracking.model_size", "algo_tracking.model_size_tip", sizes, size))
            form_.set("gui_model_size", name(kModelSizes[static_cast<size_t>(size)]));

        int mode = gaze_mode_of(form_);
        std::vector<std::string> modes;
        for (const auto key : kGazeModes) modes.push_back(tr("algo_tracking.next_gaze_mode_" + name(key)));
        if (select("gaze mode", "algo_tracking.next_gaze_mode", "algo_tracking.next_gaze_mode_tip", modes, mode))
            form_.set("gui_NEXT_gaze_mode", name(kGazeModes[static_cast<size_t>(mode)]));
        fused = mode == static_cast<int>(GazeMode::Fused);
        if (!fused) {
            int eye = dominant_eye_of(form_);
            std::vector<std::string> eyes;
            for (const auto key : kDominantEyes) eyes.push_back(tr("algo_tracking.next_dominant_eye_" + name(key)));
            if (select("dominant eye", "algo_tracking.next_dominant_eye", "algo_tracking.next_dominant_eye_tip", eyes, eye))
                form_.set("gui_NEXT_dominant_eye", name(kDominantEyes[static_cast<size_t>(eye)]));
        }
    }
    settings::hint(ctx, tr(fused ? "preferences.model_hint" : "preferences.size_hint"));
}

void AlgoPage::preview_section(cui_ctx* ctx, bool next) {
    const bool small = settings::short_window(ctx);
    const auto box = settings::section(ctx, tr("algo_widget.eye_preview"), 18);
    {
        const float gap = small ? 20.0f : 32.0f;
        const float available = std::min(1000.0f, cui_viewport_size(ctx).x - 48);
        const float columns = (available - (small ? 28 : 40) - gap) / 2;
        // Leave room for the preview controls at the bottom of a short window.
        const float height = std::max(104.0f, cui_viewport_size(ctx).y - (small ? 426 : 500));
        const float width = std::min(columns, height * 2.25f);
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = gap, .align = CUI_ALIGN_START, .justify = CUI_JUSTIFY_CENTER});
        for (EyePanel& eye : eyes_) eye.tracking_view(ctx, width, live_, true);
    }
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
    ui::output_legend(ctx, next);
    ui::spacer(ctx);
    const bool running = runs_.gaze_preview_running();
    if (ui::button(ctx, tr(running ? "tracking.stop_preview" : "tracking.preview_btn"),
                   {.icon = CUI_ICON_EYE, .id = "preview", .tooltip = tr("tracking.preview_btn_tip")})) {
        if (running)
            runs_.stop_gaze_preview();
        else
            runs_.start_gaze_preview(true);
    }
}

}  // namespace etvr
