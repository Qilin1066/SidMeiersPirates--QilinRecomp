// msvcr71's mathematics. The compiler calls the _CI functions with their operands on the x87 stack. Each result is the
// correctly rounded one (or within its last bit, for pow and the hyperbolic ones), worked out here in double-doubles
// rather than by the host's library, whose last bits differ between systems: a run is the same on every one.
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

#include "crt.hpp"
#include "strf.hpp"
#include "x87_math.hpp"

namespace qilin::host::win {
namespace {
namespace xm = rt::xm;
using xm::dd;

const double kIndefinite = std::bit_cast<double>(0xFFF8000000000000ull);
constexpr double kInfinity = std::numeric_limits<double>::infinity();

// 2^(x.hi + x.lo).
double two_to(dd x) {
    if (x.hi >= 1024.0) return kInfinity;
    if (x.hi < -1076.0) return 0.0;
    const double whole = std::nearbyint(x.hi), part = x.hi - whole;  // exact
    dd m{1.0, 0.0};
    const dd rest = xm::two_sum(part, x.lo);
    if (rest.hi != 0.0 && std::fabs(rest.hi) >= 0x1p-60) {
        bool halved = false;
        m = xm::add(m, xm::exp2m1_dd<xm::expm1_slow_kernel>(rest.hi, halved));
        m = xm::mul(m, xm::add(dd{1.0, 0.0}, xm::mul(xm::kLn2, rest.lo)));
    } else {
        m = xm::add(m, xm::mul(xm::kLn2, rest.hi));
    }
    const int k = int(whole);
    if (k >= -1021 && k <= 1023) return xm::round(xm::scale(m, xm::pow2(k)));
    if (k > 1023) return xm::round(xm::scale(m, xm::pow2(k - 1))) * 2.0;
    return xm::round_scaled(xm::scale(m, 0x1p-76), -k - 76);  // below the normal range
}
// e^x as a double-double times 2^*k, for |x| < 800.
dd exp_dd(double x, int* k) {
    const dd y = xm::mul(xm::kInvLn2, x);
    const double whole = std::nearbyint(y.hi);
    *k = int(whole);
    const dd rest = xm::add(y, dd{-whole, 0.0});
    if (std::fabs(rest.hi) < 0x1p-60) return xm::add(dd{1.0, 0.0}, xm::mul(xm::kLn2, rest.hi));
    bool halved = false;
    const dd m = xm::add(dd{1.0, 0.0}, xm::exp2m1_dd<xm::expm1_slow_kernel>(rest.hi, halved));
    return xm::mul(m, xm::add(dd{1.0, 0.0}, xm::mul(xm::kLn2, rest.lo)));
}

bool is_integer(double v) { return std::floor(v) == v; }
bool is_odd(double v) { return is_integer(v) && std::fabs(v) < 0x1p53 && std::fmod(std::fabs(v), 2.0) == 1.0; }

double power(double x, double y) {
    if (std::isnan(x) || std::isnan(y)) return std::isnan(x) ? x : y;
    if (y == 0.0) return 1.0;
    const double ax = std::fabs(x);
    if (std::isinf(y)) {
        if (ax == 1.0) return kIndefinite;
        return (ax > 1.0) == (y > 0) ? kInfinity : 0.0;
    }
    const bool minus = std::signbit(x) && is_odd(y);
    if (x == 0.0 || std::isinf(x)) {
        const double v = (x == 0.0) == (y > 0) ? 0.0 : kInfinity;
        return minus ? -v : v;
    }
    if (x < 0 && !is_integer(y)) return kIndefinite;
    double v = 1.0;
    if (y == 1.0) {
        v = ax;
    } else if (ax != 1.0) {
        const dd logarithm = xm::log2(ax);
        // Far past what a double holds, before the product itself overflows.
        if (std::fabs(logarithm.hi) * 0x1p-20 * std::fabs(y) > 0x1p-8)
            v = (logarithm.hi > 0) == (y > 0) ? kInfinity : 0.0;
        else v = two_to(xm::mul(logarithm, y));
    }
    return minus ? -v : v;
}
double exponential(double x) {
    if (std::isnan(x)) return x;
    if (x > 710.0) return kInfinity;
    if (x < -746.0) return 0.0;
    if (x == 0.0) return 1.0;
    return two_to(xm::mul(xm::kInvLn2, x));
}
double sinh_of(double x) {
    if (!std::isfinite(x) || x == 0.0) return x;
    const double ax = std::fabs(x);
    if (ax > 711.0) return x < 0 ? -kInfinity : kInfinity;
    double v;
    if (ax < 0.3) {
        // The series: x + x^3/3! + x^5/5! ...
        const dd x2 = xm::two_prod(ax, ax);
        dd sum{1.0, 0.0};
        for (int n = 17; n > 1; n -= 2) sum = xm::add(dd{1.0, 0.0}, xm::div(xm::mul(x2, sum), double(n * (n - 1))));
        v = xm::round(xm::mul(sum, ax));
    } else {
        int k = 0;
        const dd e = exp_dd(ax, &k);
        const dd half = xm::scale(e, 0.5);
        const dd less = k < 60 ? xm::scale(xm::div(dd{0.5, 0.0}, e), xm::pow2(-2 * k)) : dd{0.0, 0.0};
        v = xm::round(xm::sub(half, less)) * xm::pow2(k - 1) * 2.0;
    }
    return x < 0 ? -v : v;
}
double cosh_of(double x) {
    if (std::isnan(x)) return x;
    const double ax = std::fabs(x);
    if (ax > 711.0) return kInfinity;
    int k = 0;
    const dd e = exp_dd(ax, &k);
    const dd less = k < 60 ? xm::scale(xm::div(dd{0.5, 0.0}, e), xm::pow2(-2 * k)) : dd{0.0, 0.0};
    const double v = xm::round(xm::add(xm::scale(e, 0.5), less));
    return k > 0 ? v * xm::pow2(k - 1) * 2.0 : v;
}
double tanh_of(double x) {
    if (std::isnan(x) || x == 0.0) return x;
    const double ax = std::fabs(x);
    if (ax > 20.0) return x < 0 ? -1.0 : 1.0;
    double v;
    if (ax < 0.3) {
        const dd x2 = xm::two_prod(ax, ax);
        dd s{1.0, 0.0}, h{1.0, 0.0};
        for (int n = 19; n > 1; n -= 2) s = xm::add(dd{1.0, 0.0}, xm::div(xm::mul(x2, s), double(n * (n - 1))));
        for (int n = 18; n > 1; n -= 2) h = xm::add(dd{1.0, 0.0}, xm::div(xm::mul(x2, h), double(n * (n - 1))));
        v = xm::round(xm::mul(xm::div(s, h), ax));
    } else {
        // 1 - 2 / (e^2x + 1)
        int k = 0;
        const dd e = exp_dd(2.0 * ax, &k);
        v = xm::round(xm::sub(dd{1.0, 0.0}, xm::div(dd{2.0, 0.0}, xm::add(xm::scale(e, xm::pow2(k)), dd{1.0, 0.0}))));
    }
    return x < 0 ? -v : v;
}
// atan2 of (y, x) in double-doubles where both are positive.
double arc(dd y, dd x, bool from_pi, bool minus) {
    // The kernel takes at most 1.
    const bool over = y.hi > x.hi;
    dd a = xm::atan_kernel(over ? xm::div(x, y) : xm::div(y, x));
    if (over) a = xm::sub(xm::kPi2, a);
    if (from_pi) a = xm::sub(xm::kPi, a);
    const double v = xm::round(a);
    return minus ? -v : v;
}
// The other side of a right triangle with the longest 1, each step rounded to a double as MSVCR71's fpatan code has it.
dd other_side(double v) { return {std::sqrt((1.0 - v) * (1.0 + v)), 0.0}; }
double arc_sine(double v) {
    if (std::isnan(v) || v == 0.0) return v;
    const double a = std::fabs(v);
    if (a > 1.0) return kIndefinite;
    if (a == 1.0) return v < 0 ? -xm::kPi2.hi : xm::kPi2.hi;
    if (a < 0x1p-28) return v;
    return arc(dd{a, 0.0}, other_side(a), false, v < 0);
}
double arc_cosine(double v) {
    if (std::isnan(v)) return v;
    const double a = std::fabs(v);
    if (a > 1.0) return kIndefinite;
    if (v == 1.0) return 0.0;
    if (v == -1.0) return xm::kPi.hi;
    if (a < 0x1p-60) return xm::kPi2.hi;
    return arc(other_side(a), dd{a, 0.0}, v < 0, false);
}

void ci_acos(rt::Context& c) { ret_float(c, arc_cosine(pop_st0(c)), 0); }
void ci_asin(rt::Context& c) { ret_float(c, arc_sine(pop_st0(c)), 0); }
void ci_exp(rt::Context& c) { ret_float(c, exponential(pop_st0(c)), 0); }
void ci_sinh(rt::Context& c) { ret_float(c, sinh_of(pop_st0(c)), 0); }
void ci_cosh(rt::Context& c) { ret_float(c, cosh_of(pop_st0(c)), 0); }
void ci_tanh(rt::Context& c) { ret_float(c, tanh_of(pop_st0(c)), 0); }
void ci_pow(rt::Context& c) {
    const double y = pop_st0(c), x = pop_st0(c);
    ret_float(c, power(x, y), 0);
}
void ci_fmod(rt::Context& c) {
    const double y = pop_st0(c), x = pop_st0(c);
    const bool none = std::isinf(x) || y == 0.0;
    ret_float(c, std::isnan(x) ? x : std::isnan(y) ? y : none ? kIndefinite : x == 0.0 ? 0.0 : std::fmod(x, y), 0);
}
// A double or a float as a 64-bit integer, its fraction dropped.
void crt_ftol(rt::Context& c) {
    const double v = pop_st0(c);
    const uint64_t i = v >= -0x1p63 && v < 0x1p63 ? uint64_t(int64_t(v)) : 0x8000000000000000ull;
    ret64(c, i, 0);
}
void crt_floor(rt::Context& c) { ret_float(c, std::floor(arg_double(c, 0)), 0); }
void crt_ceil(rt::Context& c) { ret_float(c, std::ceil(arg_double(c, 0)), 0); }
// Below the normal range the bits that don't fit are dropped, not rounded.
void crt_ldexp(rt::Context& c) {
    const double v = arg_double(c, 0);
    const int32_t by = int32_t(arg(c, 2));
    double r = std::ldexp(v, by);
    if (std::isfinite(v) && std::fabs(r) < 0x1p-1022 && v != 0.0) {
        int e = 0;
        const double m = std::frexp(v, &e);
        const int64_t bits = int64_t(e) + by + 1074;  // what is left of the mantissa
        r = bits <= 0 ? std::copysign(0.0, v) : std::ldexp(std::trunc(std::ldexp(m, int(bits))), -1074);
    }
    ret_float(c, r, 0);
}
void crt_modf(rt::Context& c) {
    const double v = arg_double(c, 0);
    double whole = v, part = v;
    if (std::isinf(v)) part = std::copysign(0.0, v);
    else if (!std::isnan(v)) whole = std::trunc(v), part = std::copysign(v - whole, v);
    put64(c, arg(c, 2), std::bit_cast<uint64_t>(whole));
    ret_float(c, part, 0);
}
void crt_finite(rt::Context& c) { ret(c, std::isfinite(arg_double(c, 0)), 0); }
void crt_isnan(rt::Context& c) { ret(c, std::isnan(arg_double(c, 0)), 0); }
void crt_fpclass(rt::Context& c) {
    const uint64_t bits = ld32(c, c.esp + 4) | uint64_t(ld32(c, c.esp + 8)) << 32;
    const bool minus = (bits >> 63) != 0;
    const uint64_t exponent = bits >> 52 & 0x7FF, fraction = bits & 0xFFFFFFFFFFFFFull;
    if (exponent == 0x7FF && fraction) return ret(c, fraction >> 51 ? 2 : 1, 0);
    if (exponent == 0x7FF) return ret(c, minus ? 4 : 0x200, 0);
    if (exponent) return ret(c, minus ? 8 : 0x100, 0);
    if (fraction) return ret(c, minus ? 0x10 : 0x80, 0);
    ret(c, minus ? 0x20 : 0x40, 0);
}

// The control word, in the C runtime's bits and the processor's.
constexpr uint32_t kExceptions[6][2] = {{0x10, 1}, {0x80000, 2}, {8, 4}, {4, 8}, {2, 0x10}, {1, 0x20}};
uint32_t from_processor(uint32_t cw) {
    uint32_t v = 0;
    for (const auto& [crt, x87] : kExceptions)
        if (cw & x87) v |= crt;
    constexpr uint32_t kRounding[4] = {0, 0x100, 0x200, 0x300}, kPrecision[4] = {0x20000, 0, 0x10000, 0};
    return v | kRounding[cw >> 10 & 3] | kPrecision[cw >> 8 & 3] | (cw & 0x1000 ? 0x40000 : 0);
}
uint32_t to_processor(uint32_t v, uint32_t cw) {
    cw &= ~0x1F3Fu;
    for (const auto& [crt, x87] : kExceptions)
        if (v & crt) cw |= x87;
    cw |= (v >> 8 & 3) << 10;
    cw |= (v & 0x30000) == 0x20000 ? 0 : (v & 0x30000) == 0x10000 ? 0x200 : 0x300;
    return cw | (v & 0x40000 ? 0x1000 : 0);
}
void control(rt::Context& c, uint32_t value, uint32_t mask) {
    const uint32_t v = (from_processor(c.fpcw) & ~mask) | (value & mask);
    if (mask) c.fpcw = to_processor(v, c.fpcw);
    ret(c, v, 0);
}
void crt_control87(rt::Context& c) { control(c, arg(c, 0), arg(c, 1)); }
void crt_controlfp(rt::Context& c) { control(c, arg(c, 0), arg(c, 1) & ~0x80000u); }

void crt_rand(rt::Context& c) {
    uint32_t& seed = thread_data(c).seed;
    seed = seed * 214013u + 2531011u;
    ret(c, seed >> 16 & 0x7FFF, 0);
}
void crt_srand(rt::Context& c) {
    thread_data(c).seed = arg(c, 0);
    ret(c, c.eax, 0);
}
// What the game gives it returns 0: an error's result is then the default one, which is what the functions above give.
void crt_setusermatherr(rt::Context& c) { ret(c, 0, 0); }

}  // namespace

void register_crt_math() {
    static constexpr Import crt[] = {
        {"_CIacos", ci_acos},         {"_CIasin", ci_asin},         {"_CIexp", ci_exp},       {"_CIsinh", ci_sinh},
        {"_CIcosh", ci_cosh},         {"_CItanh", ci_tanh},         {"_CIpow", ci_pow},       {"_CIfmod", ci_fmod},
        {"_ftol", crt_ftol},          {"floor", crt_floor},         {"ceil", crt_ceil},       {"ldexp", crt_ldexp},
        {"modf", crt_modf},           {"_finite", crt_finite},      {"_isnan", crt_isnan},    {"_fpclass", crt_fpclass},
        {"_control87", crt_control87}, {"_controlfp", crt_controlfp}, {"rand", crt_rand},     {"srand", crt_srand},
        {"__setusermatherr", crt_setusermatherr},
    };
    register_imports("msvcr71.dll", crt);
}

}  // namespace qilin::host::win
