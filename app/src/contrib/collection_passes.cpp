#include "contrib/collection_passes.hpp"

#include <fmt/format.h>
#include <sodium.h>

#include <algorithm>
#include <cmath>

#include "contrib/round3.hpp"
#include "core/i18n.hpp"
#include "platform/tts.hpp"

namespace etvr::contrib {
namespace {

// Jitter grid base positions, ordered as a smooth snake path
constexpr DotPosition kJitterGridBase[] = {
    // left outer column, bottom to top
    {-0.60, -0.60},
    {-0.85, -0.26},
    {-0.43, -0.46},
    {-0.36, 0.00},
    {-0.85, 0.33},
    {-0.43, 0.46},
    {-0.60, 0.60},
    // across to the top centre, then inward
    {0.00, 0.85},
    {0.00, 0.39},
    {-0.26, 0.16},
    {-0.17, -0.23},
    {0.00, -0.39},
    // bottom centre, then outward to the right
    {0.00, -0.85},
    {0.43, -0.46},
    {0.26, -0.16},
    {0.36, 0.00},
    {0.17, 0.23},
    {0.43, 0.46},
    // right outer column, top to bottom
    {0.60, 0.60},
    {0.85, 0.33},
    {0.85, -0.26},
    {0.60, -0.60},
};
// The headset's field of view is a rectangle, but the corners seen through a lens are round
constexpr double kJitterMaxRadius = 0.879;

constexpr DotPosition kBlinkdotBase[] = {{-0.45, 0.35}, {0.45, 0.35}, {0.45, -0.35}, {-0.45, -0.35}};
constexpr double kBlinkdotJitter = 0.12;

// Python's random.Random(text): MT19937 keyed with the text and its SHA-512
class PythonRandom {
public:
    explicit PythonRandom(std::string_view text) {
        std::vector<uint8_t> bytes(text.begin(), text.end());
        bytes.resize(text.size() + crypto_hash_sha512_BYTES);
        crypto_hash_sha512(bytes.data() + text.size(), reinterpret_cast<const uint8_t*>(text.data()), text.size());
        // One big-endian number, as 32-bit words from the lowest up, without leading zeros
        std::vector<uint32_t> key((bytes.size() + 3) / 4, 0);
        for (size_t i = 0; i < bytes.size(); ++i) key[i / 4] |= uint32_t{bytes[bytes.size() - 1 - i]} << (8 * (i % 4));
        while (key.size() > 1 && key.back() == 0) key.pop_back();
        seed(key);
    }

    double uniform(double a, double b) {
        const uint32_t high = next() >> 5, low = next() >> 6;
        return a + (b - a) * ((high * 67108864.0 + low) * (1.0 / 9007199254740992.0));
    }

private:
    static constexpr size_t kN = 624, kM = 397;

    // init_by_array of the reference implementation
    void seed(const std::vector<uint32_t>& key) {
        state_[0] = 19650218u;
        for (uint32_t i = 1; i < kN; ++i) state_[i] = 1812433253u * mixed(i - 1) + i;
        size_t i = 1, j = 0;
        for (size_t k = std::max(kN, key.size()); k; --k) {
            state_[i] = (state_[i] ^ (mixed(i - 1) * 1664525u)) + key[j] + static_cast<uint32_t>(j);
            if (++j >= key.size()) j = 0;
            step(i);
        }
        for (size_t k = kN - 1; k; --k) {
            state_[i] = (state_[i] ^ (mixed(i - 1) * 1566083941u)) - static_cast<uint32_t>(i);
            step(i);
        }
        state_[0] = 0x80000000u;
    }
    uint32_t mixed(size_t i) const { return state_[i] ^ (state_[i] >> 30); }
    void step(size_t& i) {
        if (++i < kN) return;
        state_[0] = state_[kN - 1];
        i = 1;
    }

    uint32_t next() {
        if (index_ >= kN) {
            for (size_t k = 0; k < kN; ++k) {
                const uint32_t y = (state_[k] & 0x80000000u) | (state_[(k + 1) % kN] & 0x7fffffffu);
                state_[k] = state_[(k + kM) % kN] ^ (y >> 1) ^ (y & 1 ? 0x9908b0dfu : 0u);
            }
            index_ = 0;
        }
        uint32_t y = state_[index_++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9d2c5680u;
        y ^= (y << 15) & 0xefc60000u;
        return y ^ (y >> 18);
    }

    std::array<uint32_t, kN> state_{};
    size_t index_ = kN;
};

DotPosition jittered(PythonRandom& random, const DotPosition& base, double jitter) {
    const double x = std::clamp(base.x + random.uniform(-jitter, jitter), -1.0, 1.0);
    const double y = std::clamp(base.y + random.uniform(-jitter, jitter), -1.0, 1.0);
    return {x, y};
}

std::string prompt_key(std::string_view key) { return fmt::format("data_collection_prompts.{}", key); }

}  // namespace

std::string prompt_text(std::string_view key) { return tr(prompt_key(key)); }

std::shared_ptr<Event> say(std::string_view key) {
    const std::string full = prompt_key(key);
    return tts::speak(tr(full), i18n::active_language(), tr_english(full));
}

const std::vector<CollectionPrompt>& collection_prompts() {
    static const std::vector<CollectionPrompt> prompts = {
        {true, "Look left", "look_left"},
        {true, "Look left and squint", "look_left_squint"},
        {true, "Look right", "look_right"},
        {true, "Look right and squint", "look_right_squint"},
        {true, "Look up", "look_up"},
        {true, "Look up and squint", "look_up_squint"},
        {true, "Look down", "look_down"},
        {true, "Look down and squint", "look_down_squint"},
        {true, "Look top-left", "look_top_left"},
        {true, "Look top-right", "look_top_right"},
        {true, "Look bottom-left", "look_bottom_left"},
        {true, "Look bottom-right", "look_bottom_right"},
        {true, "Look straight", "look_straight"},
        {true, "Look straight and squint", "look_straight_squint"},
        {false, "Close your eyes", "close_eyes"},
        {false, "Squeeze your eyes shut", "squeeze_shut"},
        {true, "Widen your eyes and look straight", "widen_straight"},
        {true, "Widen your eyes and look left", "widen_left"},
        {true, "Widen your eyes and look right", "widen_right"},
        {true, "Raise eyebrows fully and look forward", "brows_up_full"},
        {true, "Raise eyebrows halfway and look forward", "brows_up_half"},
        {true, "Lower eyebrows fully and look forward", "brows_down_full"},
        {true, "Lower eyebrows halfway and look forward", "brows_down_half"},
        {false, "Close your eyes and look in random direction", "close_random"},
        {false, "Look in a full circle starting now", "full_circle"},
    };
    return prompts;
}

const std::vector<OverlayPass>& overlay_passes() {
    static const std::vector<OverlayPass> passes = {
        {100, "gaze", "gaze", 20},
        {101, "squint", "squint", 20},
        {102, "widen", "widen", 20},
        {105, "brows_dn_full", "brows_dn_full", 4},
        {103, "brows_up_full", "brows_up_full", 4},
        {106, "brows_dn_half", "brows_dn_half", 4},
        {104, "brows_up_half", "brows_up_half", 4},
    };
    return passes;
}

std::vector<DotPosition> jittered_grid_positions(std::string_view session_seed, int pass_index, int n, double jitter) {
    PythonRandom random(fmt::format("{}:{}", session_seed, pass_index));
    std::vector<DotPosition> all;
    for (const DotPosition& base : kJitterGridBase) {
        auto [x, y] = jittered(random, base, jitter);
        const double r2 = x * x + y * y;
        if (r2 > kJitterMaxRadius * kJitterMaxRadius) {
            const double scale = kJitterMaxRadius / std::sqrt(r2);
            x *= scale;
            y *= scale;
        }
        all.push_back({round3(x), round3(y)});
    }
    if (n >= static_cast<int>(all.size())) return all;
    const double step = static_cast<double>(all.size()) / n;
    std::vector<DotPosition> picked;
    for (int i = 0; i < n; ++i) picked.push_back(all[static_cast<size_t>(i * step)]);
    return picked;
}

std::vector<DotPosition> blinkdot_positions(std::string_view session_seed) {
    PythonRandom random(fmt::format("{}:blinkdot", session_seed));
    std::vector<DotPosition> out;
    for (const DotPosition& base : kBlinkdotBase) {
        const DotPosition dot = jittered(random, base, kBlinkdotJitter);
        out.push_back({round3(dot.x), round3(dot.y)});
    }
    return out;
}

std::string dot_label(std::string_view prefix, DotPosition dot) { return fmt::format("{}_x{:+.3f}_y{:+.3f}", prefix, dot.x, dot.y); }

}  // namespace etvr::contrib
