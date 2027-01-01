#pragma once

#include <array>
#include <cmath>
#include <cstddef>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define PIRATES_FOUR_SSE2 1
#elif defined(_M_ARM64) || defined(__aarch64__)
#include <arm_neon.h>
#define PIRATES_FOUR_NEON 1
#endif

// Four floats, or two doubles, at once. Each operation rounds as the same one on single numbers does, and none is put
// together with another, so what is worked out with them has the same bits.
namespace pirates::d3d9::four {

#if defined(PIRATES_FOUR_SSE2)

struct Floats {
    __m128 v;
    static Floats load(const float* at) noexcept { return {_mm_loadu_ps(at)}; }
    static Floats all(float value) noexcept { return {_mm_set1_ps(value)}; }
    void store(float* at) const noexcept { _mm_storeu_ps(at, v); }
    friend Floats operator+(Floats a, Floats b) noexcept { return {_mm_add_ps(a.v, b.v)}; }
    friend Floats operator-(Floats a, Floats b) noexcept { return {_mm_sub_ps(a.v, b.v)}; }
    friend Floats operator*(Floats a, Floats b) noexcept { return {_mm_mul_ps(a.v, b.v)}; }
};
struct Doubles {
    __m128d v;
    static Doubles load(const double* at) noexcept { return {_mm_loadu_pd(at)}; }
    static Doubles all(double value) noexcept { return {_mm_set1_pd(value)}; }
    void store(double* at) const noexcept { _mm_storeu_pd(at, v); }
    friend Doubles operator+(Doubles a, Doubles b) noexcept { return {_mm_add_pd(a.v, b.v)}; }
    friend Doubles operator-(Doubles a, Doubles b) noexcept { return {_mm_sub_pd(a.v, b.v)}; }
    friend Doubles operator*(Doubles a, Doubles b) noexcept { return {_mm_mul_pd(a.v, b.v)}; }
};
inline bool same_bits(const float* a, const float* b) noexcept {
    const auto equal = _mm_cmpeq_epi32(_mm_castps_si128(_mm_loadu_ps(a)), _mm_castps_si128(_mm_loadu_ps(b)));
    return _mm_movemask_epi8(equal) == 0xffff;
}
// Each of `yes` where that lane of `value` is zero, or finite and no less than `least` away from it, and of `no` else.
inline Floats where_usual(Floats a, Floats b, float least, Floats yes, Floats no) noexcept {
    const auto usual = [&](__m128 x) {
        const auto size = _mm_andnot_ps(_mm_set1_ps(-0.0f), x);
        return _mm_or_ps(_mm_cmpeq_ps(x, _mm_setzero_ps()),
                         _mm_and_ps(_mm_cmpgt_ps(size, _mm_set1_ps(least)), _mm_cmple_ps(size, _mm_set1_ps(3.402823466e38f))));
    };
    const auto both = _mm_and_ps(usual(a.v), usual(b.v));
    return {_mm_or_ps(_mm_and_ps(both, yes.v), _mm_andnot_ps(both, no.v))};
}

#elif defined(PIRATES_FOUR_NEON)

struct Floats {
    float32x4_t v;
    static Floats load(const float* at) noexcept { return {vld1q_f32(at)}; }
    static Floats all(float value) noexcept { return {vdupq_n_f32(value)}; }
    void store(float* at) const noexcept { vst1q_f32(at, v); }
    friend Floats operator+(Floats a, Floats b) noexcept { return {vaddq_f32(a.v, b.v)}; }
    friend Floats operator-(Floats a, Floats b) noexcept { return {vsubq_f32(a.v, b.v)}; }
    friend Floats operator*(Floats a, Floats b) noexcept { return {vmulq_f32(a.v, b.v)}; }
};
struct Doubles {
    float64x2_t v;
    static Doubles load(const double* at) noexcept { return {vld1q_f64(at)}; }
    static Doubles all(double value) noexcept { return {vdupq_n_f64(value)}; }
    void store(double* at) const noexcept { vst1q_f64(at, v); }
    friend Doubles operator+(Doubles a, Doubles b) noexcept { return {vaddq_f64(a.v, b.v)}; }
    friend Doubles operator-(Doubles a, Doubles b) noexcept { return {vsubq_f64(a.v, b.v)}; }
    friend Doubles operator*(Doubles a, Doubles b) noexcept { return {vmulq_f64(a.v, b.v)}; }
};
inline bool same_bits(const float* a, const float* b) noexcept {
    const auto equal = vceqq_u32(vreinterpretq_u32_f32(vld1q_f32(a)), vreinterpretq_u32_f32(vld1q_f32(b)));
    return vminvq_u32(equal) == 0xffffffffu;
}
inline Floats where_usual(Floats a, Floats b, float least, Floats yes, Floats no) noexcept {
    const auto usual = [&](float32x4_t x) {
        const auto size = vabsq_f32(x);
        return vorrq_u32(vceqq_f32(x, vdupq_n_f32(0)),
                         vandq_u32(vcgtq_f32(size, vdupq_n_f32(least)), vcleq_f32(size, vdupq_n_f32(3.402823466e38f))));
    };
    return {vbslq_f32(vandq_u32(usual(a.v), usual(b.v)), yes.v, no.v)};
}

#else
#error "Neither SSE2 nor NEON"
#endif

// Products of 4x4 matrices in rows, a being applied to a row vector first.
inline void multiply(const float* a, const float* b, float* out) noexcept {
    const auto b0 = Floats::load(b), b1 = Floats::load(b + 4), b2 = Floats::load(b + 8), b3 = Floats::load(b + 12);
    std::array<Floats, 4> rows;
    for (std::size_t row = 0; row < 4; ++row) {
        const auto* const from = a + row * 4;
        rows[row] = Floats::all(from[0]) * b0 + Floats::all(from[1]) * b1 + Floats::all(from[2]) * b2 +
                    Floats::all(from[3]) * b3;
    }
    for (std::size_t row = 0; row < 4; ++row) rows[row].store(out + row * 4);
}
// As sums that start at zero.
inline void multiply(const double* a, const double* b, double* out) noexcept {
    std::array<Doubles, 8> halves;
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t half = 0; half < 2; ++half) {
            auto sum = Doubles::all(0.0);
            for (std::size_t k = 0; k < 4; ++k)
                sum = sum + Doubles::all(a[row * 4 + k]) * Doubles::load(b + k * 4 + half * 2);
            halves[row * 2 + half] = sum;
        }
    }
    for (std::size_t half = 0; half < 8; ++half) halves[half].store(out + half * 2);
}
// a + (b - a) * at, 16 times.
inline void mix(const double* a, const double* b, double at, double* out) noexcept {
    const auto part = Doubles::all(at);
    for (std::size_t k = 0; k < 16; k += 2) {
        const auto from = Doubles::load(a + k);
        (from + (Doubles::load(b + k) - from) * part).store(out + k);
    }
}

} // namespace pirates::d3d9::four
