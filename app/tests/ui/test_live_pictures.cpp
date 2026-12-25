// macOS: the window shows live pictures from behind the frame (ui/cui_sw_window.h). Frame and pictures together must look like
// the same frame drawn as a whole
#ifdef __APPLE__
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <opencv2/imgproc.hpp>
#include <span>

#include "doctest.h"
#include "ui/shot.hpp"
#include "ui/widgets.hpp"
extern "C" {
#include "ui/cui_sw_window.h"
}

using namespace etvr;

namespace {

constexpr int kWidth = 420, kHeight = 300;

// Without hard edges: those would show how each side rounds positions
cv::Mat ramp(int width, int height, int seed) {
    cv::Mat picture(height, width, CV_8UC3);
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) picture.at<cv::Vec3b>(y, x) = cv::Vec3b(cv::Vec3i(x, 2 * y, seed * 10));
    return picture;
}

class Renderer {
public:
    // live: as the window does it, with the pixels kept between the frames and the pictures behind them. Else each frame is whole
    explicit Renderer(bool live) : renderer_(cui_sw_create()) {
        cui_sw_set_incremental(renderer_, live);
        cui__sw_set_under(renderer_, live);
        cui_ctx_desc desc{};
        desc.renderer = cui_sw_iface(renderer_);
        ctx_ = cui_create(&desc);
        cui_set_viewport(ctx_, kWidth, kHeight, 1);
    }
    Renderer(const Renderer&) = delete;
    ~Renderer() {
        cui_destroy(ctx_);
        cui_sw_destroy(renderer_);
    }

    void frame(const std::function<void(cui_ctx*)>& build, bool light) {
        cui_begin_frame(ctx_, 1.0f / 60);
        {
            const ui::Frame root(ctx_, light);
            build(ctx_);
        }
        cui_end_frame(ctx_);
        cui_sw_render(renderer_, cui_get_draw_data(ctx_), pixels.data, kWidth, kHeight, static_cast<int>(pixels.step), CUI_SW_RGBA);
    }
    std::span<const cui__sw_under> pictures() const {
        const cui__sw_under* under = nullptr;
        const int count = cui__sw_last_under(renderer_, &under);
        return {under, static_cast<size_t>(count)};
    }
    int changed_parts() const {
        const int(*parts)[4] = nullptr;
        return cui__sw_last_parts(renderer_, &parts);
    }

    cv::Mat pixels = cv::Mat::zeros(kHeight, kWidth, CV_8UC4);

private:
    cui_sw_renderer* renderer_;
    cui_ctx* ctx_;
};

struct Window {
    Renderer live{true}, whole{false};

    void frame(const std::function<void(cui_ctx*)>& build, bool light = false) {
        live.frame(build, light);
        whole.frame(build, light);
    }
    size_t pictures() const { return live.pictures().size(); }
    // The largest difference between what the window shows and the whole frame
    int error() const {
        cv::Mat behind = cv::Mat::zeros(kHeight, kWidth, CV_8UC4);
        for (const cui__sw_under& u : live.pictures()) {
            // At their own size here, so without stretching. The edge goes one pixel beyond, under the smooth border
            const cv::Mat picture(u.h, u.w, CV_8UC4, const_cast<uint8_t*>(u.rgba));
            const int left = cvRound(-u.uv[0] * static_cast<float>(u.w)), top = cvRound(-u.uv[1] * static_cast<float>(u.h));
            const int right = cvRound((u.uv[2] - 1) * static_cast<float>(u.w)), bottom = cvRound((u.uv[3] - 1) * static_cast<float>(u.h));
            cv::Mat wide;
            cv::copyMakeBorder(picture, wide, top, bottom, left, right, cv::BORDER_REPLICATE);
            const cv::Point at(static_cast<int>(u.rect[0]), static_cast<int>(u.rect[1]));
            REQUIRE(at + cv::Point(wide.size()) == cv::Point(static_cast<int>(u.rect[2]), static_cast<int>(u.rect[3])));
            wide.copyTo(behind(cv::Rect(at, wide.size())));
        }
        int worst = 0;
        for (int y = 0; y < kHeight; y++)
            for (int x = 0; x < kWidth; x++) {
                const cv::Vec4b front = live.pixels.at<cv::Vec4b>(y, x), back = behind.at<cv::Vec4b>(y, x), want = whole.pixels.at<cv::Vec4b>(y, x);
                for (int c = 0; c < 3; c++) worst = std::max(worst, std::abs(front[c] + back[c] * (255 - front[3]) / 255 - want[c]));
            }
        return worst;
    }
};

}  // namespace

TEST_CASE("live pictures behind the frame look as if they were drawn in it") {
    Window window;
    uint64_t version = 0;
    std::string label = "one";
    bool second = true, veil = false;
    const auto build = [&](cui_ctx* ctx) {
        const auto page = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .pad = 20, .gap = 10});
        ui::text(ctx, label);
        const auto row = ui::row(ctx, {.gap = 12});
        {
            const auto stack = ui::stack(ctx, {.width = CUI_PX(160), .height = CUI_PX(120)});
            ui::image(ctx, "left", ramp(160, 120, static_cast<int>(version)), version, {.width = 160, .height = 120, .radius = 8});
            if (veil) {
                const auto over = ui::column(ctx, {.width = CUI_FILL, .height = CUI_FILL, .bg = {0, 0, 0, 175}, .radius = 8});
                ui::text(ctx, "Connecting");
            }
        }
        if (second) ui::image(ctx, "right", ramp(100, 90, 12 + static_cast<int>(version)), version, {.width = 100, .height = 90});
    };
    const auto next = [&](bool light = false) {
        version++;
        window.frame(build, light);
    };
    window.frame(build);
    CHECK(window.pictures() == 0);  // made, not updated yet: may be an icon
    next();
    CHECK(window.pictures() == 2);
    CHECK(window.error() <= 2);

    next();
    CHECK(window.live.changed_parts() == 0);  // only the pictures are new
    CHECK(window.error() <= 2);
    label = "two";
    next();
    CHECK(window.live.changed_parts() > 0);
    CHECK(window.error() <= 2);
    veil = true;
    next();
    CHECK(window.error() <= 2);
    second = false;
    window.frame(build);
    CHECK(window.pictures() == 1);
    CHECK(window.error() <= 2);
    next(true);
    CHECK(window.error() <= 2);
    veil = false;
    second = true;  // the other picture's place in the renderer is taken again
    window.frame(build, true);
    CHECK(window.error() <= 2);
    next(true);
    CHECK(window.pictures() == 2);
    CHECK(window.error() <= 2);
    window.frame([](cui_ctx* ctx) { ui::text(ctx, "another page"); }, true);
    CHECK(window.pictures() == 0);
    CHECK(window.error() == 0);
}
#endif
