// A short burst of confetti behind a page's content (the end of the setup wizard)
#pragma once
#include <cui/cui.h>

#include <random>
#include <vector>

namespace etvr {

class Confetti {
public:
    static constexpr int kPieces = 70;
    static constexpr double kLifeS = 5.0;

    explicit Confetti(unsigned seed = std::random_device{}()) : random_(seed) {}

    // Starts a burst with the next frame(). Does nothing when animations are off in the system settings
    void burst();
    void stop();
    bool active() const { return pending_ || !pieces_.empty(); }
    // Call first inside a ui::stack that fills the page; the content on top keeps the clicks
    void frame(cui_ctx* ctx);

    struct Piece {
        double x, y, vx, vy, w, h, gravity, spin, phase, flutter, tilt, turn;
        cui_color color;
    };
    const std::vector<Piece>& pieces() const { return pieces_; }
    void launch(double width, double height);
    // Moves the pieces on. The area may have changed its height
    void step(double seconds, double height);

private:
    std::mt19937 random_;
    std::vector<Piece> pieces_;
    double age_ = 0;
    bool pending_ = false;
};

}  // namespace etvr
