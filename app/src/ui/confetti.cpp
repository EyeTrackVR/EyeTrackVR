#include "ui/confetti.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "ui/native.hpp"

namespace etvr {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDrag = 1.7;       // of the speed, lost per second
constexpr double kGravity = 520.0;  // points/s2
constexpr std::array<cui_color, 6> kColors{{{0xb3, 0x9d, 0xf3, 255},
                                            {0x7c, 0x5c, 0xff, 255},
                                            {0xff, 0x8f, 0xb1, 255},
                                            {0xff, 0xd8, 0x4a, 255},
                                            {0x6f, 0xe0, 0xa8, 255},
                                            {0x6c, 0xc7, 0xff, 255}}};

struct Shown {
    const Confetti::Piece* pieces;
    size_t count;
};

void paint(cui_ctx* ctx, cui_rect rect, void* user) {
    const auto& shown = *static_cast<const Shown*>(user);
    for (size_t i = 0; i < shown.count; i++) {
        const Confetti::Piece& p = shown.pieces[i];
        // Tumbling: the height a turning piece shows
        const double w = p.w / 2, h = std::max(1.0, p.h * std::abs(std::sin(p.phase)) / 2);
        const double c = std::cos(p.tilt), s = std::sin(p.tilt);
        const auto at = [&](double x, double y) {
            return cui_vec2{rect.x + static_cast<float>(p.x + x * c - y * s), rect.y + static_cast<float>(p.y + x * s + y * c)};
        };
        const cui_vec2 corners[4] = {at(-w, -h), at(w, -h), at(w, h), at(-w, h)};
        cui_draw_polygon(ctx, corners, 4, p.color);
    }
}

}  // namespace

void Confetti::burst() {
    stop();
    pending_ = native::animations_enabled();
}

void Confetti::stop() {
    pending_ = false;
    pieces_.clear();
}

void Confetti::launch(double width, double height) {
    const auto uniform = [this](double low, double high) { return std::uniform_real_distribution<double>(low, high)(random_); };
    pending_ = false;
    pieces_.clear();
    age_ = 0;
    for (int i = 0; i < kPieces; i++) {
        // Cannons in the two bottom corners, aimed inwards
        const bool left = i % 2 == 0;
        const double angle = uniform(50, 82) * kPi / 180, speed = uniform(0.75, 1.5);
        Piece p{};
        p.vx = (left ? 1 : -1) * std::cos(angle) * speed * width * 2.0;
        p.vy = -std::sin(angle) * speed * (height * 1.7 + 330);
        p.x = left ? 0 : width;
        p.y = height;
        p.w = uniform(6, 10);
        p.h = uniform(8, 14);
        p.gravity = kGravity * uniform(0.8, 1.1);
        p.spin = uniform(5, 11);
        p.phase = uniform(0, 2 * kPi);
        p.flutter = uniform(15, 45);
        p.tilt = uniform(0, 2 * kPi);
        p.turn = uniform(-4, 4);
        p.color = kColors[std::uniform_int_distribution<size_t>(0, kColors.size() - 1)(random_)];
        pieces_.push_back(p);
    }
}

void Confetti::step(double seconds, double height) {
    age_ += seconds;
    if (age_ > kLifeS) pieces_.clear();
    const double dt = std::min(0.05, seconds), keep = std::exp(-kDrag * dt);
    for (Piece& p : pieces_) {
        p.vx *= keep;
        p.vy = p.vy * keep + p.gravity * dt;
        p.phase += p.spin * dt;
        p.tilt += p.turn * dt;
        p.x += (p.vx + std::cos(p.phase) * p.flutter) * dt;
        p.y += p.vy * dt;
    }
    std::erase_if(pieces_, [&](const Piece& p) { return p.y > height + 12 && p.vy > 0; });
}

void Confetti::frame(cui_ctx* ctx) {
    if (!active()) return;
    auto& shown = *static_cast<Shown*>(cui_frame_alloc(ctx, sizeof(Shown)));
    const cui_rect area = cui_canvas(ctx, "confetti", CUI_FILL, CUI_FILL, paint, &shown, 0).rect;
    if (pending_ && area.w > 0)  // the size is known from the canvas' second frame on
        launch(area.w, area.h);
    else if (!pending_)
        step(cui_delta_time(ctx), area.h);
    // A copy: it is painted at the frame's end, when the page may have closed
    auto* const pieces = static_cast<Piece*>(cui_frame_alloc(ctx, pieces_.size() * sizeof(Piece)));
    std::copy(pieces_.begin(), pieces_.end(), pieces);
    shown = {pieces, pieces_.size()};
    cui_request_redraw(ctx);
}

}  // namespace etvr
