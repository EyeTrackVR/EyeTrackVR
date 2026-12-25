#include "ui/vrcft_page.hpp"

#include <algorithm>
#include <array>

#include "core/i18n.hpp"
#include "osc/vrcft_module_messenger.hpp"

namespace etvr {

namespace {

struct Threshold {
    const char* key;
    const char* label;
    float min, max;
};
// Pairs, side by side where there is room
constexpr std::array<Threshold, 10> kThresholds{{
    {"gui_WidenThresholdV1_min", "vrcft.widen_v1_min", 0, 1},
    {"gui_WidenThresholdV1_max", "vrcft.widen_v1_max", 0, 2},
    {"gui_WidenThresholdV2_min", "vrcft.widen_v2_min", 0, 2},
    {"gui_WidenThresholdV2_max", "vrcft.widen_v2_max", 0, 2},
    {"gui_SqueezeThresholdV1_min", "vrcft.squeeze_v1_min", 0, 1},
    {"gui_SqueezeThresholdV1_max", "vrcft.squeeze_v1_max", 0, 2},
    {"gui_SqueezeThresholdV2_min", "vrcft.squeeze_v2_min", 0, 1},
    {"gui_SqueezeThresholdV2_max", "vrcft.squeeze_v2_max", -2, 0},
    {"gui_EyebrowThresholdRising", "vrcft.eyebrow_rising", 0, 1},
    {"gui_EyebrowThresholdLowering", "vrcft.eyebrow_lowering", 0, 2},
}};

constexpr float kEntryWidth = 130;
constexpr float kColumnGap = 24;
constexpr float kAround = 86;          // left and right of the section's content, in all
constexpr float kStepperButtons = 122;  // of a slider's row, right of the track
constexpr float kShortestTrack = 140;  // of a slider; with less there is one column

}  // namespace

VrcftPage::VrcftPage(AppContext app, OscQueue& queue, settings::Restart restart)
    : app_(app),
      form_(app.config, [&queue](const Json& changes) { queue_module_settings(queue, changes); }),
      restart_(restart ? std::move(restart) : settings::restart_with(app.navigator)) {}

const std::string& VrcftPage::title() const { return tr("nav.vrcft"); }

PageStyle VrcftPage::style() const { return {.icon = icons::kFace, .in_navigation = wanted()}; }

void VrcftPage::frame(cui_ctx* ctx) {
    if (!wanted()) return app_.navigator.show("settings");  // the output was changed elsewhere
    const auto page = settings::page(ctx, "page");
    const auto box = settings::section(ctx, tr("settings_base.section_vrcft"));
    const auto body = settings::body(ctx);
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 20, .wrap = true});
        form_.checkbox(ctx, "gui_ShouldEmulateEyeWiden", tr("vrcft.emulate_eye_widen"));
        form_.checkbox(ctx, "gui_ShouldEmulateEyeSquint", tr("vrcft.emulate_eye_squint"));
        form_.checkbox(ctx, "gui_ShouldEmulateEyebrows", tr("vrcft.emulate_eyebrows"));
    }
    ui::separator(ctx);
    const float half = (std::min(cui_viewport_size(ctx).x - kAround, settings::kBodyWidth) - kColumnGap) / 2;
    float label_width = 0;
    for (const Threshold& t : kThresholds) label_width = std::max(label_width, settings::widest(ctx, {tr(t.label)}));
    const bool wide = half - label_width - kStepperButtons >= kShortestTrack;
    {
        const auto fields = ui::column(ctx, {.width = CUI_FILL, .max_width = std::max(half, 400.0f), .gap = 8});
        const auto entry = [&](const char* key, const char* label, const settings::Parse& parse) {
            const auto field = ui::field(ctx, tr(label));
            form_.entry(ctx, key, parse, {.width = CUI_PX(kEntryWidth)});
        };
        entry("gui_VRCFTModuleIPAddress", "vrcft.module_listening_ip", settings::parse_ipv4);
        entry("gui_VRCFTModulePort", "vrcft.module_listening_port", settings::parse_port);
        entry("gui_OutputMultiplier", "vrcft.module_output_multiplier", settings::parse_float);
    }
    ui::separator(ctx);
    const auto stepper = [&](const Threshold& t) {
        const auto cell = ui::column(ctx, {.width = CUI_FILL});
        settings::stepper(ctx, form_, t.key, tr(t.label), t.min, t.max, {.step = 0.01f, .format = "%.2f", .label_width = label_width});
    };
    const auto rows = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
    for (size_t i = 0; i < kThresholds.size(); i += 2) {
        const auto pair = wide ? ui::row(ctx, {.width = CUI_FILL, .gap = kColumnGap}) : ui::column(ctx, {.width = CUI_FILL, .gap = 8});
        stepper(kThresholds[i]);
        stepper(kThresholds[i + 1]);
    }
}

void VrcftPage::bottom_row(cui_ctx* ctx) { settings::bottom_buttons(ctx, app_, nullptr, restart_); }

}  // namespace etvr
