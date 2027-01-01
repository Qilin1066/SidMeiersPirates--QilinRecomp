// Many loud sounds at once can come to more than full scale, and what was over it was cut flat, which crackles. Here the
// whole mix goes down for that moment instead, in time (64 frames, 1.3 ms, ahead) and back within a fifth of a second.
// Where nothing is over full scale the samples are as they were, 1.3 ms later.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace qilin::audio {

class Limiter {
public:
    static constexpr uint32_t kAhead = 64;
    static constexpr float kCeiling = 0.999f;

    // Left and right by turns, in place.
    void process(float* io, uint32_t frames) {
        for (uint32_t i = 0; i < frames; ++i) {
            float* const frame = io + 2 * size_t(i);
            const float loud = std::max(std::fabs(frame[0]), std::fabs(frame[1]));
            // What this frame needs, or what is left of the last loud moment.
            held_ = held_ > kDone ? 1.0f : held_ + (1.0f - held_) * kBack;
            if (loud > kCeiling) held_ = std::min(held_, kCeiling / loud);
            needs_[at_] = held_;
            quiet_ = held_ < 1.0f ? 0 : std::min(quiet_ + 1, 2 * kAhead);
            float gain = 1;
            if (quiet_ < 2 * kAhead) {
                // The least any of the frames waiting needs, and the mean of that: there before the peak is.
                lows_[at_] = *std::min_element(needs_.begin(), needs_.end());
                float sum = 0;
                for (const float low : lows_) sum += low;
                gain = sum / float(kAhead);
            } else {
                lows_[at_] = 1;
            }
            waiting_[2 * size_t(at_)] = frame[0], waiting_[2 * size_t(at_) + 1] = frame[1];
            at_ = (at_ + 1) % kAhead;
            frame[0] = waiting_[2 * size_t(at_)] * gain, frame[1] = waiting_[2 * size_t(at_) + 1] * gain;
        }
    }

private:
    static constexpr float kBack = 1.0f / 2400.0f;  // of the way back in each frame: 50 ms
    static constexpr float kDone = 0.9999f;
    static constexpr std::array<float, kAhead> ones() {
        std::array<float, kAhead> a{};
        a.fill(1.0f);
        return a;
    }
    std::array<float, kAhead> needs_ = ones(), lows_ = ones();
    std::array<float, 2 * size_t(kAhead)> waiting_{};
    float held_ = 1;
    uint32_t at_ = 0, quiet_ = 2 * kAhead;
};

}  // namespace qilin::audio
