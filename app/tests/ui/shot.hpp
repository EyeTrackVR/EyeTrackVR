// Draws UI without a window or display, sends it input, and saves PNGs.
// Set ETVR_SHOTS to a folder to keep the pictures that tests make
#pragma once
#include <cui/cui.h>
#include <cui/cui_render.h>

#include <cstdlib>
#include <functional>
#include <opencv2/core/mat.hpp>
#include <string>

#include "core/i18n.hpp"
#include "ui/widgets.hpp"

namespace etvr::test {

struct ShotOptions {
    int width = 900, height = 700;
    bool light = false;
    std::string language = "en";
    float scale = 1;
};

class Shot {
public:
    using Build = std::function<void(cui_ctx*)>;

    explicit Shot(const ShotOptions& options = {}) : options_(options), renderer_(cui_sw_create()) {
        i18n::init(options.language);
        cui_ctx_desc desc{};
        desc.renderer = cui_sw_iface(renderer_);
        desc.theme = options.light ? CUI_THEME_LIGHT : CUI_THEME_DARK;
        desc.accent = theme::kAccent;
        ctx_ = cui_create(&desc);
        cui_set_viewport(ctx_, static_cast<float>(options.width), static_cast<float>(options.height), options.scale);
    }
    Shot(const Shot&) = delete;
    ~Shot() {
        cui_destroy(ctx_);
        cui_sw_destroy(renderer_);
    }

    cui_ctx* ctx() { return ctx_; }

    // Builds count frames, 1/60 s apart. build draws the page's content inside a ui::Frame
    void frames(const Build& build, int count = 1) {
        raw_frames(
            [&](cui_ctx* ctx) {
                const ui::Frame frame(ctx, options_.light);
                build(ctx);
            },
            count);
    }
    // For what brings its own ui::Frame, like the shell
    void raw_frames(const Build& build, int count = 1) {
        for (int i = 0; i < count; i++) {
            cui_begin_frame(ctx_, 1.0f / 60);
            build(ctx_);
            cui_end_frame(ctx_);
        }
    }

    void move(float x, float y) { cui_input_mouse_move(ctx_, x, y); }
    void move_to(cui_rect rect) { move(rect.x + rect.w / 2, rect.y + rect.h / 2); }
    void press() { cui_input_mouse_button(ctx_, CUI_MOUSE_LEFT, true); }
    void release() { cui_input_mouse_button(ctx_, CUI_MOUSE_LEFT, false); }
    void click(cui_rect rect, const Build& build) {
        move_to(rect);
        frames(build);
        press();
        frames(build);
        release();
        frames(build);
    }
    void key(cui_key key, const Build& build) {
        cui_input_key(ctx_, key, true, 0);
        frames(build);
        cui_input_key(ctx_, key, false, 0);
        frames(build);
    }
    void type(const char* text) { cui_input_text(ctx_, text); }

    // The last frame, RGBA
    cv::Mat pixels() {
        const cui_draw_data* data = cui_get_draw_data(ctx_);
        cv::Mat out(data->height_px, data->width_px, CV_8UC4);
        cui_sw_render(renderer_, data, out.data, out.cols, out.rows, static_cast<int>(out.step), CUI_SW_RGBA);
        return out;
    }
    bool save(const std::string& path) {
        const cv::Mat out = pixels();
        return cui_write_png(path.c_str(), out.data, out.cols, out.rows, static_cast<int>(out.step));
    }
    // Into the folder ETVR_SHOTS names, if any
    void keep(const std::string& name) {
        if (const char* folder = std::getenv("ETVR_SHOTS")) save(std::string(folder) + "/" + name + ".png");
    }

private:
    ShotOptions options_;
    cui_sw_renderer* renderer_;
    cui_ctx* ctx_;
};

}  // namespace etvr::test
