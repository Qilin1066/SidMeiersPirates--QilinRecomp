// Low notes and high ones louder or quieter, as the knobs of a radio do it: a shelf below 150 Hz and one above 4 kHz.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace qilin::audio {

class Tone {
public:
    // Left and right by turns, in place, at 48 kHz; `bass` and `treble` in decibels. At 0 the samples aren't touched.
    void process(float* io, uint32_t frames, float bass, float treble) {
        if (bass != bass_) bass_ = bass, low_ = shelf(150, bass, false);
        if (treble != treble_) treble_ = treble, high_ = shelf(4000, treble, true);
        if (bass_ != 0) run(low_, kept_[0], io, frames);
        else kept_[0] = {};
        if (treble_ != 0) run(high_, kept_[1], io, frames);
        else kept_[1] = {};
    }

private:
    struct Shelf {
        float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    };
    using Kept = std::array<std::array<float, 2>, 2>;  // for each side

    static Shelf shelf(double at, double decibels, bool above) {
        const double a = std::pow(10.0, decibels / 40), w = 6.283185307179586 * at / 48000, c = above ? -std::cos(w) : std::cos(w);
        const double slope = std::sin(w) / std::sqrt(2.0) * 2 * std::sqrt(a), turned = above ? -1 : 1;
        const double whole = (a + 1) + (a - 1) * c + slope;
        return {float(a * ((a + 1) - (a - 1) * c + slope) / whole), float(turned * 2 * a * ((a - 1) - (a + 1) * c) / whole),
                float(a * ((a + 1) - (a - 1) * c - slope) / whole), float(turned * -2 * ((a - 1) + (a + 1) * c) / whole),
                float(((a + 1) + (a - 1) * c - slope) / whole)};
    }
    static void run(const Shelf& f, Kept& kept, float* io, uint32_t frames) {
        for (size_t side = 0; side < 2; ++side) {
            auto& k = kept[side];
            for (size_t i = side; i < 2 * size_t(frames); i += 2) {
                const float in = io[i], out = f.b0 * in + k[0];
                k[0] = f.b1 * in - f.a1 * out + k[1] + 1e-20f;
                k[1] = f.b2 * in - f.a2 * out;
                io[i] = out;
            }
        }
    }

    Shelf low_, high_;
    std::array<Kept, 2> kept_{};
    float bass_ = 0, treble_ = 0;
};

}  // namespace qilin::audio
