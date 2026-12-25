#include "doctest.h"
#include "trackers/eye_falloff.hpp"

using namespace etvr;

namespace {

constexpr double kThreshold = 0.3;

struct Pair {
    EyeFalloff falloff;
    Settings settings;
    double now = 5;

    Pair() { settings.gui_eye_dominant_diff_thresh = kThreshold; }
    double report(EyeId eye, double x) { return falloff.apply(settings, eye, {x, 0}, 0, now).x; }
    // Gives the eye an average speed
    void move(EyeId eye, double speed) {
        const double start = now;
        for (int i = 0; i < 16; ++i) falloff.update_velocity(eye, {i % 2 * speed * 0.01, 0}, start + i * 0.01);
        CHECK(falloff.velocity(eye) == doctest::Approx(speed));
    }
};

}  // namespace

TEST_CASE("speed is averaged over 15 frames and a pause does not count") {
    EyeFalloff f;
    CHECK(f.update_velocity(EyeId::Left, {0, 0}, 1.0) == 0);
    CHECK(f.update_velocity(EyeId::Left, {0.03, 0.04}, 1.01) == doctest::Approx(5));
    CHECK(f.update_velocity(EyeId::Left, {0.03, 0.04}, 1.02) == 0);
    CHECK(f.velocity(EyeId::Left) == doctest::Approx(2.5));
    CHECK(f.update_velocity(EyeId::Left, {1, 1}, 3.0) == 0);
    CHECK(f.velocity(EyeId::Left) == doctest::Approx(2.5));
    for (int i = 1; i <= 15; ++i) f.update_velocity(EyeId::Left, {1, 1}, 3 + i * 0.01);
    CHECK(f.velocity(EyeId::Left) == 0);
    CHECK(f.velocity(EyeId::Right) == 0);
}

TEST_CASE("without a mode, a fresh partner or a divergence each eye keeps its own gaze") {
    Pair p;
    p.report(EyeId::Left, 0);
    CHECK(p.report(EyeId::Right, 0.9) == 0.9);

    p.settings.gui_outer_side_falloff = true;
    CHECK(p.report(EyeId::Left, 0.8) == 0.8);  // the right eye has not reported yet
    CHECK(p.report(EyeId::Right, 0.7) == 0.7);
    p.now += 0.6;
    CHECK(p.report(EyeId::Right, 0.1) == 0.1);  // the left eye's camera stopped
}

TEST_CASE("a dominant eye drives both once they disagree") {
    for (const bool left : {true, false}) {
        Pair p;
        (left ? p.settings.gui_left_eye_dominant : p.settings.gui_right_eye_dominant) = true;
        const double chosen = left ? 0.0 : 0.6;
        p.report(EyeId::Left, 0);
        CHECK(p.report(EyeId::Right, 0.6) == chosen);
        CHECK(p.report(EyeId::Left, 0) == chosen);
        CHECK(p.report(EyeId::Right, 0.2) == 0.2);
    }
}

TEST_CASE("a closed eye mirrors the open one and reads as unsteady") {
    Pair p;
    p.settings.gui_outer_side_falloff = true;
    p.report(EyeId::Right, 0.4);
    p.falloff.set_openness(EyeId::Left, 0.1);
    CHECK(p.report(EyeId::Left, -0.7) == 0.4);
    CHECK(p.falloff.velocity(EyeId::Left) > p.falloff.velocity(EyeId::Right));
}

TEST_CASE("falloff follows the steadier eye until both agree well again") {
    Pair p;
    p.settings.gui_outer_side_falloff = true;
    p.move(EyeId::Left, 0.1);
    p.move(EyeId::Right, 0.9);
    p.report(EyeId::Left, 0);
    CHECK(p.report(EyeId::Right, 0.5) == 0);
    CHECK(p.falloff.latched_eye() == EyeId::Left);
    CHECK(p.report(EyeId::Left, 0.05) == 0.05);
    // The right eye calming down does not flip the choice
    p.now += 0.2;
    p.move(EyeId::Left, 0.9);
    p.move(EyeId::Right, 0.1);
    CHECK(p.report(EyeId::Right, 0.45) == 0.05);
    // Just under the threshold is not enough
    CHECK(p.report(EyeId::Right, 0.05 + 0.8 * kThreshold) == 0.05);
    CHECK(p.report(EyeId::Right, 0.15) == 0.15);
    CHECK_FALSE(p.falloff.latched_eye());
}
