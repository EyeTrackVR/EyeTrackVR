#include "ui/wizard_cameras.hpp"

#include <algorithm>
#include <cmath>

#include "camera/psvr2_toolkit.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "ui/widgets.hpp"

namespace etvr {

namespace {

const log::Logger logger("setup_wizard");

std::string trimmed(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return "";
    return std::string(text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1));
}

CaptureSource as_source(std::string text) { return text.empty() ? CaptureSource{} : CaptureSource{std::move(text)}; }

}  // namespace

WizardCameras::WizardCameras(ConfigStore& config, TrackingController& tracking, bool psvr2_supported)
    : config_(config), tracking_(tracking), psvr2_supported_(psvr2_supported), not_used_(tr("wizard.cameras_not_used")) {}

void WizardCameras::enter(const std::string& headset) {
    headset_ = headset;
    mode_ = app_mode(headset);
    if (mode_ == "frame" || headset == scanned_headset_) return;
    scanned_headset_ = headset;
    autofilled_.reset();
    guessed_ = false;
    scanning_ = false;  // forgets a scan still running for the other headset
    const auto [left, right] = saved_sources();
    fields_ = {add_label(left), add_label(right)};  // the list offers both
    if (one_camera()) fields_.right.clear();
    rescan();
}

// ---- Labels ----

// The saved sources this headset can have: the PSVR2's cameras are only for a PSVR2
std::pair<CaptureSource, CaptureSource> WizardCameras::saved_sources() const {
    const auto usable = [&](const CaptureSource& source) {
        if (headset_ == "psvr" && psvr2_supported_) return !psvr2::replaceable(source);
        return !is_psvr2_source(source);
    };
    const ConfigPtr config = config_.get();
    const CaptureSource &left = config->left_eye.capture_source, &right = config->right_eye.capture_source;
    return {usable(left) ? left : CaptureSource{}, usable(right) ? right : CaptureSource{}};
}

std::string WizardCameras::label_for(const CaptureSource& source) const {
    if (!has_source(source)) return "";
    const std::string value = source_text(source);
    for (const auto& [label, known] : values_)
        if (known == value) return label;
    std::string label = source_label(source);
    // Another camera has this name
    const bool taken = std::any_of(values_.begin(), values_.end(), [&](const auto& entry) { return entry.first == label; });
    return taken ? value : label;
}

// label_for, which value_for then knows
std::string WizardCameras::add_label(const CaptureSource& source) {
    std::string label = label_for(source);
    if (label.empty()) return label;
    const auto known = std::find_if(values_.begin(), values_.end(), [&](const auto& entry) { return entry.first == label; });
    if (known == values_.end()) values_.emplace_back(label, source_text(source));
    return label;
}

std::string WizardCameras::value_for(std::string_view text) const {
    const std::string label = trimmed(text);
    if (label == not_used_) return "";
    for (const auto& [known, value] : values_)
        if (known == label) return value;
    return label;
}

std::vector<std::string> WizardCameras::choices() const {
    std::vector<std::string> labels;
    for (const FoundSource& source : found_) labels.push_back(source.label);
    // Keep a source that is set but was not found: the scan skips ports in use
    const auto [left, right] = saved_sources();
    for (const CaptureSource* source : {&left, &right}) {
        std::string label = label_for(*source);
        if (!label.empty() && std::find(labels.begin(), labels.end(), label) == labels.end()) labels.push_back(std::move(label));
    }
    labels.push_back(not_used_);
    return labels;
}

void WizardCameras::follow_language() {
    const std::string& now = tr("wizard.cameras_not_used");
    if (now == not_used_) return;
    for (std::string* field : {&fields_.left, &fields_.right})
        if (*field == not_used_) *field = now;
    not_used_ = now;
}

// ---- The choice ----

std::pair<CaptureSource, CaptureSource> WizardCameras::selected() const {
    if (mode_ == "frame") {
        const Assignment built_in = proposed_assignment("frame", {});
        return {as_source(built_in.left), as_source(built_in.right)};
    }
    const CaptureSource left = as_source(value_for(fields_.left));
    return {left, one_camera() ? left : as_source(value_for(fields_.right))};
}

bool WizardCameras::can_apply() const {
    const auto [left, right] = selected();
    return has_source(left) || has_source(right);
}

void WizardCameras::swap() {
    std::swap(fields_.left, fields_.right);
    guessed_ = false;
}

// ---- Scanning ----

void WizardCameras::rescan() {
    if (scanning_) return;
    const int scan = ++scan_;
    scanning_ = true;
    const std::weak_ptr alive(alive_);
    try {
        tracking_.scan([this, alive, scan](const SourceMap& found, bool done) {
            if (!alive.expired()) on_scan(scan, found, done);
        });
    } catch (const std::exception& e) {
        logger.error("Camera scan failed: {}", e.what());
        on_scan(scan, {}, true);
        return;
    }
    ui_thread::post_after(kScanWatchdogS, [this, alive, scan] {
        if (!alive.expired() && scan == scan_) end_scan();
    });
}

void WizardCameras::on_scan(int scan, const SourceMap& found, bool done) {
    if (scan != scan_) return;
    found_ = sources_from_scan(found);
    if (headset_ != "psvr") std::erase_if(found_, [](const FoundSource& s) { return s.kind == SourceKind::Psvr2; });
    for (const FoundSource& source : found_) {
        const auto known = std::find_if(values_.begin(), values_.end(), [&](const auto& entry) { return entry.first == source.label; });
        if (known == values_.end())
            values_.emplace_back(source.label, source.value);
        else
            known->second = source.value;
    }
    // Known already: no need to wait for the scan
    if (std::any_of(found_.begin(), found_.end(), [](const FoundSource& s) { return s.kind == SourceKind::Psvr2; })) autofill();
    if (done) end_scan();
}

void WizardCameras::end_scan() {
    if (!scanning_) return;
    scanning_ = false;
    autofill();
}

void WizardCameras::autofill() {
    // Never over a choice the user made
    const Fields current{trimmed(fields_.left), trimmed(fields_.right)};
    if (current != Fields{} && current != autofilled_) return;
    const Assignment proposed = proposed_assignment(headset_, found_);
    if (proposed.left.empty() && proposed.right.empty()) {
        guessed_ = false;
        return;
    }
    fields_ = {add_label(as_source(proposed.left)), one_camera() ? "" : add_label(as_source(proposed.right))};
    autofilled_ = fields_;
    guessed_ = !proposed.sure;
}

// ---- The step ----

void WizardCameras::status_row(cui_ctx* ctx) {
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 10});
    if (scanning_) {
        ui::spinner(ctx, 16);
        ui::text(ctx, tr("wizard.cameras_searching"), {.width = CUI_FILL});
    } else if (found_.empty()) {
        ui::text(ctx, tr("wizard.cameras_none_found"), {.width = CUI_FILL});
    } else {
        // The PSVR2 entry is always there: it says nothing about what is connected
        const auto cameras = std::count_if(found_.begin(), found_.end(), [](const FoundSource& s) { return s.kind != SourceKind::Psvr2; });
        ui::text(ctx, cameras ? tr("wizard.cameras_found", {{"count", std::to_string(cameras)}}) : "", {.width = CUI_FILL});
    }
    if (ui::button(ctx, tr("wizard.cameras_rescan_btn"), {.icon = CUI_ICON_REFRESH_CW, .enabled = !scanning_, .id = "rescan"})) rescan();
}

void WizardCameras::fields(cui_ctx* ctx) {
    const std::vector<std::string> items = choices();
    const std::string& left = tr(one_camera() ? "wizard.cameras_one" : "wizard.cameras_left");
    const std::string& right = tr("wizard.cameras_right");
    const float size = cui_theme_get(ctx)->text_body;
    float width = cui_measure_text(ctx, CUI_FONT_BODY, size, left.c_str(), -1).width;
    if (!one_camera()) width = std::max(width, cui_measure_text(ctx, CUI_FONT_BODY, size, right.c_str(), -1).width);

    const auto box = ui::section(ctx, "");
    const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
    {
        const auto column = ui::column(ctx, {.width = CUI_FILL, .gap = 8});
        const auto camera = [&](const char* id, const std::string& label, std::string& value) {
            const auto line = ui::field(ctx, label, {.label_width = std::ceil(width) + 1});
            ui::combo(ctx, id, value, items);
        };
        camera("left", left, fields_.left);
        if (!one_camera()) camera("right", right, fields_.right);
    }
    if (!one_camera() && ui::button(ctx, tr("wizard.cameras_swap_btn"), {.icon = CUI_ICON_REPEAT, .id = "swap"})) swap();
}

void WizardCameras::frame(cui_ctx* ctx) {
    follow_language();
    if (mode_ == "frame") {
        ui::text(ctx, tr("wizard.cameras_intro_frame"), {.width = CUI_FILL});
        return;
    }
    if (headset_ == "psvr" && psvr2_supported_)
        ui::text(ctx, tr("wizard.cameras_intro_psvr2", {{"source", psvr2::kLabel}}), {.width = CUI_FILL});
    else
        ui::text(ctx, tr(one_camera() ? "wizard.cameras_intro_bigscreen" : "wizard.cameras_intro_etvr"), {.width = CUI_FILL});
    status_row(ctx);
    if (!scanning_ && found_.empty()) {
        ui::muted(ctx, tr(one_camera() ? "wizard.cameras_help_bigscreen" : "wizard.cameras_help_etvr"), {.width = CUI_FILL});
        if (!one_camera()) ui::muted(ctx, tr("wizard.cameras_help_quest"), {.width = CUI_FILL});
    }
    fields(ctx);
    if (!scanning_ && !found_.empty() && guessed_ && Fields{trimmed(fields_.left), trimmed(fields_.right)} == autofilled_)
        ui::text(ctx, tr("wizard.cameras_guess"), {.size = 12, .width = CUI_FILL});
    ui::muted(ctx, tr("wizard.cameras_manual_hint"), {.width = CUI_FILL});
}

}  // namespace etvr
