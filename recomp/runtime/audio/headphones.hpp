// For headphones: a little of each side also reaches the other ear, duller and a moment later, as it does from two
// speakers. Sounds far to one side, which headphones put inside that ear alone, come from beside the head instead.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace qilin::audio {

class Headphones {
public:
    static constexpr uint32_t kLater = 13, kBlend = 480;  // frames: 0.27 ms, the way around a head; and for the switch

    // Left and right by turns, in place, at 48 kHz. Off and blended out, the samples aren't touched.
    void process(float* io, uint32_t frames, bool on) {
        if (!on && !blend_) return;
        constexpr float kPass = 0.0876f;  // one pole at 700 Hz: 1 - e^(-2 pi 700 / 48000)
        constexpr float kOther = 0.45f, kOwn = 1.0f / (1.0f + kOther);
        for (uint32_t i = 0; i < frames; ++i) {
            if (on ? blend_ < kBlend : blend_ > 0) on ? ++blend_ : --blend_;
            const float part = float(blend_) / float(kBlend);
            float* const s = io + 2 * size_t(i);
            float dull[2];
            for (size_t side = 0; side < 2; ++side) {
                float& late = late_[2 * size_t(at_) + side];
                dull[side] = low_[side] += (late - low_[side]) * kPass;
                late = s[side];
            }
            at_ = (at_ + 1) % kLater;
            const float l = (s[0] + dull[1] * kOther) * kOwn, r = (s[1] + dull[0] * kOther) * kOwn;

            s[0] += (l - s[0]) * part, s[1] += (r - s[1]) * part;
        }
        if (!on && !blend_) *this = Headphones{};
    }

private:
    std::array<float, 2 * size_t(kLater)> late_{};
    std::array<float, 2> low_{};
    uint32_t at_ = 0, blend_ = 0;
};

}  // namespace qilin::audio
