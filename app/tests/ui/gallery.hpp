// Every widget on one page, to look at and to test
#pragma once
#include <opencv2/imgproc.hpp>
#include <string>
#include <vector>

#include "core/i18n.hpp"
#include "ui/page.hpp"
#include "ui/widgets.hpp"

namespace etvr::test {

class GalleryPage final : public Page {
public:
    explicit GalleryPage(std::string title_key = "nav.tracking", const char* icon = icons::kHome) : key_(std::move(title_key)), icon_(icon) {
        cv::Mat gray(120, 160, CV_8U);
        for (int y = 0; y < gray.rows; y++)
            for (int x = 0; x < gray.cols; x++) gray.at<uchar>(y, x) = static_cast<uchar>(60 + x);
        cv::circle(gray, {80, 60}, 24, 10, cv::FILLED, cv::LINE_AA);
        picture = gray;
    }

    const std::string& title() const override { return tr(key_); }
    PageStyle style() const override { return {.icon = icon_}; }

    void frame(cui_ctx* ctx) override {
        const auto page = ui::page(ctx, "gallery");
        const auto columns = ui::row(ctx, {.width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_START});
        {
            const auto left = ui::column(ctx, {.width = CUI_FILL, .gap = 12});
            buttons(ctx);
            controls(ctx);
        }
        {
            const auto right = ui::column(ctx, {.width = CUI_FILL, .gap = 12});
            fields(ctx);
            display(ctx);
        }
    }

    void bottom_row(cui_ctx* ctx) override {
        ui::button(ctx, tr("tracking.delete_config_btn"), {.look = ui::Look::Danger});
        ui::button(ctx, tr("settings_base.show_advanced"));
    }

    void buttons(cui_ctx* ctx) {
        const auto box = ui::section(ctx, tr("nav.settings"));
        {
            const auto row = ui::row(ctx, {.gap = 8, .wrap = true});
            if (ui::button(ctx, tr("dialog.ok"), {.look = ui::Look::Accent, .id = "accent"})) clicks++;
            ui::button(ctx, tr("dialog.cancel"));
            ui::button(ctx, tr("tracking.delete_config_btn"), {.look = ui::Look::Danger, .icon = CUI_ICON_TRIANGLE_ALERT});
            ui::button(ctx, tr("nav.settings"), {.look = ui::Look::Quiet, .icon = icons::kSettings});
        }
        {
            const auto row = ui::row(ctx, {.gap = 8, .wrap = true});
            if (ui::button(ctx, tr("dialog.ok"), {.enabled = false, .id = "off", .tooltip = "Why it is off"})) clicks++;
            ui::button(ctx, tr("dialog.ok"), {.look = ui::Look::Accent, .enabled = false, .id = "accent off"});
            ui::button(ctx, tr("dialog.yes"), {.busy = true});
            ui::icon_button(ctx, "left", icons::Drawn::TurnLeft);
            ui::icon_button(ctx, "right", icons::Drawn::TurnRight, {.tooltip = "Turn"});
            ui::icon_button(ctx, "flip h", icons::Drawn::FlipHorizontal);
            ui::icon_button(ctx, "flip v", icons::Drawn::FlipVertical, {.enabled = false});
            ui::icon_button(ctx, "close", CUI_ICON_X, {.look = ui::Look::Quiet});
        }
    }

    void controls(cui_ctx* ctx) {
        const auto box = ui::section(ctx, tr("nav.algo"));
        ui::checkbox(ctx, tr("settings_general.light_mode"), checked, {.tooltip = tr("nav.tracking")});
        ui::checkbox(ctx, tr("nav.vrcft"), unchecked);
        ui::checkbox(ctx, tr("nav.vrcft"), unchecked, {.enabled = false, .id = "off"});
        ui::radio(ctx, "One", choice, 0);
        ui::radio(ctx, "Two", choice, 1);
        ui::slider(ctx, "slider", number, 0, 100);
        ui::slider(ctx, "slider off", number, 0, 100, {.format = "%.1f", .enabled = false});
        ui::progress(ctx, 0.6);
        ui::muted(ctx, tr("tracking.interface_paused"));
        ui::link(ctx, "eyetrackvr.dev");
    }

    void fields(cui_ctx* ctx) {
        const auto box = ui::section(ctx, tr("nav.tracking"));
        {
            const auto row = ui::field(ctx, tr("settings_general.language"), {.tooltip = tr("nav.settings")});
            ui::select(ctx, "language", languages, language, {.width = CUI_PX(170)});
        }
        {
            const auto row = ui::field(ctx, "Address");
            ui::combo(ctx, "camera", camera, {"COM3", "http://192.168.0.12", "/dev/video0"}, {.width = CUI_PX(170)});
        }
        {
            const auto row = ui::field(ctx, "Port");
            const ui::Edit edit = ui::entry(ctx, "port", port, {.width = CUI_PX(90)});
            if (edit.changed) edits++;
        }
        {
            const auto row = ui::field(ctx, "Wrong");
            ui::entry(ctx, "wrong", wrong, {.valid = false, .width = CUI_PX(90), .suffix = "ms"});
        }
        {
            const auto row = ui::field(ctx, "Off");
            ui::entry(ctx, "off", port, {.enabled = false, .width = CUI_PX(90)});
        }
        ui::entry(ctx, "empty", empty, {.placeholder = "Type here"});
    }

    void display(cui_ctx* ctx) {
        const auto box = ui::section(ctx, "Aa Яя あア 漢字 한글 简体");
        ui::heading(ctx, tr("tracking.interface_paused"));
        ui::image(ctx, "eye", picture, version, {.width = 160, .radius = 6});
        ui::text(ctx, "Deutsch, English, Español, Français, Italiano, 日本語, 한국어, Português (Brasil), Русский, 简体中文");
        ui::text(ctx, "Deutsch, English, Español, Français, Italiano, 日本語, 한국어, Português (Brasil), Русский, 简体中文", {.bold = true});
        const auto row = ui::row(ctx, {.gap = 8});
        ui::spinner(ctx);
        ui::text(ctx, "12.5 ms", {.tabular = true, .mono = true});
    }

    int clicks = 0, edits = 0, choice = 0, language = 0;
    bool checked = true, unchecked = false;
    float number = 35;
    std::string camera = "COM3", port = "9000", wrong = "abc", empty;
    std::vector<std::string> languages{"English", "日本語", "한국어", "简体中文", "Русский"};
    cv::Mat picture;
    uint64_t version = 1;

private:
    std::string key_;
    const char* icon_;
};

}  // namespace etvr::test
