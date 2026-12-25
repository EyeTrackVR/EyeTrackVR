#include <filesystem>
#include <memory>

#include "doctest.h"
#include "ui/gallery.hpp"
#include "ui/shell.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using test::Shot;

TEST_CASE("gallery pictures") {
    const auto folder = std::filesystem::temp_directory_path() / "etvr-ui-gallery";
    struct Look {
        const char* language;
        bool light;
    };
    for (const Look look : {Look{"en", false}, Look{"en", true}, Look{"ru", true}, Look{"ja", false}, Look{"ko", true}, Look{"zh", false}}) {
        ConfigStore config(folder);
        config.edit([&](Config& c) { c.settings.gui_light_mode = look.light; });
        Shell shell(config);
        shell.add_page("tracking", std::make_unique<test::GalleryPage>());
        shell.add_page("settings", std::make_unique<test::GalleryPage>("nav.settings", icons::kSettings));
        shell.add_page("algo", std::make_unique<test::GalleryPage>("nav.algo", icons::kConfig));
        shell.add_page("vrcft", std::make_unique<test::GalleryPage>("nav.vrcft", icons::kFace));
        Shot shot({.width = 900, .height = 760, .light = look.light, .language = look.language, .scale = 2});
        shot.raw_frames([&](cui_ctx* ctx) { shell.frame(ctx); }, 40);
        shot.keep(std::string("gallery-") + look.language + (look.light ? "-light" : "-dark"));

        const cv::Mat pixels = shot.pixels();
        const cui_color bg = theme::palette(look.light).bg;
        const cv::Vec4b corner = pixels.at<cv::Vec4b>(2, 2);
        CHECK(corner == cv::Vec4b(bg.r, bg.g, bg.b, 255));

        cui_input_focus(shot.ctx(), false);  // another window has the keyboard
        shot.raw_frames([&](cui_ctx* ctx) { shell.frame(ctx); }, 20);
        shot.keep(std::string("gallery-paused-") + look.language);
    }
}

#if defined(__APPLE__) || defined(_WIN32)  // Linux test machines often have no such fonts
TEST_CASE("every language's letters have a glyph") {
    // A missing glyph has the same width whatever the character
    Shot shot;
    shot.frames([](cui_ctx*) {});
    const auto width = [&](const char* text) { return cui_measure_text(shot.ctx(), CUI_FONT_BODY, 20, text, -1).width; };
    const float missing = width("\xEE\x80\x80");  // private use, in no text font
    for (const char* text : {"Ж", "ё", "あ", "ア", "漢", "한", "简", "ç", "ã", "…", "↑", "•"}) {
        CAPTURE(text);
        CHECK(width(text) > 0);
        CHECK(width(text) != doctest::Approx(missing));
    }
}
#endif
