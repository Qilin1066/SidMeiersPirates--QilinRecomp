// A sound at one rate brought to another: a windowed sinc over 32 frames of the source. Eight points, as before, left
// of a 22 kHz sound's highest notes only half, and put their mirror image above 11 kHz, which is heard as a fizz on
// cymbals, surf and voices. A sound played faster than the mix's own rate has what the mix can't hold taken out first
// (the sinc is made as much longer), where it would come back as whistling.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#define QILIN_SINC_SSE2 1
#include <emmintrin.h>
#elif defined(_M_ARM64) || defined(__aarch64__)
#define QILIN_SINC_NEON 1
#include <arm_neon.h>
#endif

namespace qilin::audio {

class Sinc {
public:
    static constexpr int kHalf = 16, kTaps = 2 * kHalf, kPhases = 256;
    static constexpr double kMostStep = 4;  // past it some is left to come back (nothing in the game is so fast)

    static const Sinc& get() {
        static const Sinc one;
        return one;
    }
    // How many frames before and after the cursor count at this step (source frames to one of the mix): the history
    // given to `at` begins reach(step) - 1 frames before the cursor's own.
    static int reach(double step) { return step <= 1 ? kHalf : int(std::ceil(kHalf * std::min(step, kMostStep))); }

    // `x`: left and right by turns; `part`: where between two frames, from 0 to less than 1.
    void at(const float* x, double part, double step, float out[2]) const {
        if (step > 1) return slow(x, part, std::min(step, kMostStep), out);
        const double place = part * kPhases;
        const int phase = int(place);
        const float between = float(place - phase);
        const float *const a = &rows_[size_t(phase) * kTaps], *const b = a + kTaps;
#if defined(QILIN_SINC_SSE2)
        const __m128 f = _mm_set1_ps(between);
        __m128 sum = _mm_setzero_ps();
        for (int i = 0; i < kTaps; i += 4) {
            const __m128 from = _mm_loadu_ps(a + i);
            const __m128 w = _mm_add_ps(from, _mm_mul_ps(f, _mm_sub_ps(_mm_loadu_ps(b + i), from)));
            sum = _mm_add_ps(sum, _mm_mul_ps(_mm_loadu_ps(x + 2 * i), _mm_unpacklo_ps(w, w)));
            sum = _mm_add_ps(sum, _mm_mul_ps(_mm_loadu_ps(x + 2 * i + 4), _mm_unpackhi_ps(w, w)));
        }
        float four[4];
        _mm_storeu_ps(four, sum);
        out[0] = four[0] + four[2], out[1] = four[1] + four[3];
#elif defined(QILIN_SINC_NEON)
        float32x4_t sum = vdupq_n_f32(0.0f);
        for (int i = 0; i < kTaps; i += 4) {
            const float32x4_t from = vld1q_f32(a + i);
            const float32x4_t w = vaddq_f32(from, vmulq_n_f32(vsubq_f32(vld1q_f32(b + i), from), between));
            sum = vaddq_f32(sum, vmulq_f32(vld1q_f32(x + 2 * i), vzip1q_f32(w, w)));
            sum = vaddq_f32(sum, vmulq_f32(vld1q_f32(x + 2 * i + 4), vzip2q_f32(w, w)));
        }
        const float32x2_t two = vadd_f32(vget_low_f32(sum), vget_high_f32(sum));
        vst1_f32(out, two);
#else
        out[0] = out[1] = 0;
        for (int i = 0; i < kTaps; ++i) {
            const float w = a[i] + between * (b[i] - a[i]);
            out[0] += x[2 * i] * w, out[1] += x[2 * i + 1] * w;
        }
#endif
    }

private:
    Sinc() : rows_(size_t(kPhases + 1) * kTaps), shape_(size_t(kHalf) * kPhases + 2) {
        for (size_t i = 0; i < shape_.size(); ++i) shape_[i] = float(value(double(i) / kPhases));
        for (int phase = 0; phase <= kPhases; ++phase) {
            double all = 0;
            std::array<double, kTaps> w{};
            for (int i = 0; i < kTaps; ++i)
                all += w[size_t(i)] = value(std::fabs(double(i - (kHalf - 1)) - double(phase) / kPhases));
            for (int i = 0; i < kTaps; ++i) rows_[size_t(phase) * kTaps + size_t(i)] = float(w[size_t(i)] / all);
        }
    }
    // The filter at a distance in frames: passes up to 0.47 of the rate, under a Kaiser window.
    static double value(double x) {
        if (x >= kHalf) return 0;
        constexpr double kPass = 0.94, kBeta = 7;
        const double r = x / kHalf, angle = std::numbers::pi * kPass * x;
        return (x < 1e-9 ? 1 : std::sin(angle) / angle) * kPass * bessel(kBeta * std::sqrt(1 - r * r)) / bessel(kBeta);
    }
    static double bessel(double x) {
        double sum = 1, term = 1;
        for (int k = 1; k < 40; ++k) term *= (x / (2 * k)) * (x / (2 * k)), sum += term;
        return sum;
    }
    void slow(const float* x, double part, double step, float out[2]) const {
        const int half = reach(step);
        float sum[2] = {}, all = 0;
        for (int i = 0; i < 2 * half; ++i) {
            const double place = std::fabs(double(i - (half - 1)) - part) / step * kPhases;
            const size_t k = size_t(place);
            if (k + 1 >= shape_.size()) continue;
            const float w = shape_[k] + float(place - double(k)) * (shape_[k + 1] - shape_[k]);
            sum[0] += x[2 * i] * w, sum[1] += x[2 * i + 1] * w, all += w;
        }
        out[0] = sum[0] / all, out[1] = sum[1] / all;
    }
    std::vector<float> rows_, shape_;
};

}  // namespace qilin::audio
