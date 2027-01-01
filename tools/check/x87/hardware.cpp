// The x87 as guest.hpp calculates it against the x87 of the processor this
// runs on: the same operands through rt::fadd and the rest and through the
// instructions themselves. Everything here is this project's own code.
//
// Built for x86 by Clang or GCC it runs both, 32-bit or 64-bit (the x87 is the
// same in both):
//   python -m ziglang c++ -target x86-windows-gnu -mcpu=x86_64_v3 -std=c++23 -O2 -ffp-contract=off
//     -Irecomp/runtime tools/check/x87/hardware.cpp -o hardware.exe
//   (v3: MinGW's own fma rounds twice; the other hosts' libraries don't)
//   hardware [count] [--write answers.bin]
// Any other compiler's build checks its guest.hpp against answers written
// before (MSVC has no inline assembly for x64, and ARM no x87):
//   hardware --read answers.bin
//
// An instruction's answer is the same as ours when it is that double exactly.
// Two kinds of difference are counted, not failed: a result outside a double's
// range, which the lifted registers can't hold, and the transcendentals, which
// the processor gives to 64 bits by its own reduction and ours to the nearest
// double: for those the report says how far apart they are.
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS  // fopen
#endif
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <iterator>
#include <vector>

#include "guest.hpp"

namespace rt = qilin::rt;

namespace qilin::rt {
void trap(uint32_t at, const char* why) { std::fprintf(stderr, "trap at %X: %s\n", unsigned(at), why), std::exit(1); }
void preempt() {}
}  // namespace qilin::rt

namespace {
#if defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__))
#define HAVE_X87 1
#endif

enum Op { Add, Sub, Mul, Div, AddM32, SubRM32, DivRM32, Sqrt, Round, Store32, Int16, Int32, Int64, Compare, Scale,
          Remainder, Load80, Loads64, Classify, Sin, Cos, Tan, Atan, Log, Exp, kOps };
constexpr const char* kNames[] = {"fadd", "fsub", "fmul", "fdiv", "fadd m32", "fsubr m32", "fdivr m32", "fsqrt",
    "frndint", "fst m32", "fist m16", "fist m32", "fistp m64", "fcom", "fscale", "fprem", "fld m80", "fild m64",
    "fxam", "fsin", "fcos", "fptan", "fpatan", "fyl2x", "f2xm1"};
struct Case {
    uint32_t op, cw;
    uint64_t a, b;  // ST(0) and ST(1) or the memory operand, as doubles (or the operand's own bits)
};
struct Answer {
    uint64_t mant = 0, mem = 0;  // the register's 80 bits, or what was stored
    uint32_t se = 0, sw = 0;
};
[[maybe_unused]] constexpr uint32_t kCodes = 0x4700;  // C3 C2 C1 C0

double d(uint64_t v) { return std::bit_cast<double>(v); }

#if defined(HAVE_X87)
Answer processor(const Case& c) {
    Answer r;
    uint8_t out[16]{};
    const uint16_t cw = uint16_t(c.cw), plain = 0x037F;
    uint16_t sw = 0;
    const double a = d(c.a), b = d(c.b);
    const uint32_t m32 = uint32_t(c.b);
#define TWO(ins) __asm__ volatile("fninit; fldl %[b]; fldl %[a]; fldcw %[cw]; " ins "; " \
                                  "fnstsw %[sw]; fldcw %[plain]; fstpt %[out]; fninit" \
                                  : [out] "=m"(out), [sw] "=m"(sw) : [a] "m"(a), [b] "m"(b), [cw] "m"(cw), \
                                    [plain] "m"(plain) : "st", "st(1)", "memory")
#define ONE(ins) __asm__ volatile("fninit; fldl %[a]; fldcw %[cw]; " ins "; " \
                                  "fnstsw %[sw]; fldcw %[plain]; fstpt %[out]; fninit" \
                                  : [out] "=m"(out), [sw] "=m"(sw) : [a] "m"(a), [m] "m"(m32), [cw] "m"(cw), \
                                    [plain] "m"(plain) : "st", "memory")
#define STORE(ins) __asm__ volatile("fninit; fldl %[a]; fldcw %[cw]; " ins " %[mem]; fninit" \
                                    : [mem] "=m"(r.mem) : [a] "m"(a), [cw] "m"(cw) : "st", "memory")
    switch (c.op) {
        case Add: TWO("fadd %%st(1), %%st"); break;
        case Sub: TWO(".byte 0xD8, 0xE1"); break;  // (fsub st, st(1): assemblers disagree about its name)
        case Mul: TWO("fmul %%st(1), %%st"); break;
        case Div: TWO(".byte 0xD8, 0xF1"); break;
        case AddM32: ONE("fadds %[m]"); break;
        case SubRM32: ONE("fsubrs %[m]"); break;
        case DivRM32: ONE("fdivrs %[m]"); break;
        case Sqrt: ONE("fsqrt"); break;
        case Round: ONE("frndint"); break;
        case Store32: STORE("fsts"); break;
        case Int16: STORE("fists"); break;
        case Int32: STORE("fistl"); break;
        case Int64: STORE("fistpll"); break;
        case Compare: TWO("fcom %%st(1)"); break;
        case Classify: ONE("fxam"); break;
        case Scale: TWO("fscale"); break;
        case Remainder:  // as code uses it: until C2 is clear
            __asm__ volatile("fninit; fldl %[b]; fldl %[a]; 1: fprem; fnstsw %%ax; "
                             "testw $0x400, %%ax; jnz 1b; movw %%ax, %[sw]; fstpt %[out]; fninit"
                             : [out] "=m"(out), [sw] "=m"(sw) : [a] "m"(a), [b] "m"(b) : "ax", "cc", "st", "st(1)",
                                 "memory");
            break;
        case Load80: {
            uint8_t v[16]{};
            const uint64_t mant = c.a;
            const uint16_t se = uint16_t(c.b);
            std::memcpy(v, &mant, 8), std::memcpy(v + 8, &se, 2);
            __asm__ volatile("fninit; fldt %[v]; fstpl %[mem]; fninit" : [mem] "=m"(r.mem) : [v] "m"(v) : "st",
                "memory");
            break;
        }
        case Loads64: __asm__ volatile("fninit; fildll %[v]; fstpl %[mem]; fninit" : [mem] "=m"(r.mem) : [v] "m"(c.a)
            : "st", "memory"); break;
        case Sin: ONE("fsin"); break;
        case Cos: ONE("fcos"); break;
        case Tan:
            __asm__ volatile("fninit; fldl %[a]; fptan; fnstsw %[sw]; fstp %%st(0); fstpt %[out]; fninit"
                             : [out] "=m"(out), [sw] "=m"(sw) : [a] "m"(a) : "st", "st(1)", "memory");
            break;
        case Atan: TWO("fpatan"); break;
        case Log: TWO("fyl2x"); break;
        case Exp: ONE("f2xm1"); break;
        default: break;
    }
    std::memcpy(&r.mant, out, 8);
    std::memcpy(&r.se, out + 8, 2);
    r.sw = sw & kCodes;
    return r;
}
#endif

Answer lifted(const Case& c) {  // the register as a double's bits in mem
    Answer r;
    const double a = rt::fld64(c.a), b = rt::fld64(c.b);  // (a load makes a NaN quiet)
    const auto st = [&](double v) { r.mem = std::bit_cast<uint64_t>(v); };
    uint32_t sw = 0;
    switch (c.op) {
        case Add: st(rt::fadd(c.cw, a, b)); break;
        case Sub: st(rt::fsub(c.cw, a, b)); break;
        case Mul: st(rt::fmul(c.cw, a, b)); break;
        case Div: st(rt::fdiv(c.cw, a, b)); break;
        case AddM32: st(rt::fadd_m32(c.cw, a, uint32_t(c.b))); break;
        case SubRM32: st(rt::fsubr_m32(c.cw, a, uint32_t(c.b))); break;
        case DivRM32: st(rt::fdivr_m32(c.cw, a, uint32_t(c.b))); break;
        case Sqrt: st(rt::fsqrt(c.cw, a)); break;
        case Round: st(rt::frndint(c.cw, a)); break;
        case Store32: r.mem = rt::fst32(c.cw, a); break;
        case Int16: r.mem = rt::fist16(c.cw, a); break;
        case Int32: r.mem = rt::fist32(c.cw, a); break;
        case Int64: r.mem = rt::fist64(c.cw, a); break;
        case Compare: r.sw = rt::fcom_codes(0, a, b), st(rt::fld64(c.a)); break;
        case Classify: r.sw = rt::fxam_codes(0, false, a), st(rt::fld64(c.a)); break;
        case Scale: st(rt::fscale(a, b)); break;
        case Remainder: st(rt::fprem(a, b, sw)), r.sw = sw; break;
        case Load80: st(rt::fld80(c.a, uint16_t(c.b))); break;
        case Loads64: st(double(int64_t(c.a))); break;
        case Sin: st(rt::fsin(a)); break;
        case Cos: st(rt::fcos(a)); break;
        case Tan: st(rt::ftan(a)); break;
        case Atan: st(rt::fpatan(b, a)); break;
        case Log: st(rt::fyl2x(b, a)); break;
        case Exp: st(rt::f2xm1(a)); break;
        default: break;
    }
    return r;
}

struct Rng {
    uint64_t s;
    uint64_t next() {
        uint64_t z = s += 0x9E3779B97F4A7C15ull;
        z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ z >> 27) * 0x94D049BB133111EBull;
        return z ^ z >> 31;
    }
};
uint64_t operand(Rng& rng) {
    static constexpr double kSpecial[] = {0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 2.5, -2.5, 1e-45, 0x1p-126, 0x1p-149,
        0x1.fffffep127, 0x1.fffffffffffffp1023, 0x1p-1022, 32767.5, -32768.5, 2147483647.5,
        -2147483648.5, 0x1p63, -0x1p63, 0x1p53};
    const uint64_t r = rng.next(), v = rng.next();
    switch (r % 16) {
        case 0: return std::bit_cast<uint64_t>(kSpecial[v % std::size(kSpecial)]);
        case 1: return (v & 7) == 0 ? 0x7FF0000000000000ull | (v & 1ull << 63) : (v & 7) == 1
            ? v | 0x7FF0000000000000ull : std::bit_cast<uint64_t>(double(int64_t(v) >> (r >> 8 & 63)));
        case 2: case 3: return v;  // any bits
        // a double of ordinary size
        case 4: case 5: case 6: return (v & 0x800FFFFFFFFFFFFFull) | (1023 - 8 + (r >> 8) % 20) << 52;
        case 7: return std::bit_cast<uint64_t>(double(int32_t(v)) * 0.5);
        // a float of ordinary size
        default: return ((v & 0x800FFFFFFFFFFFFFull) | (1023 - 12 + (r >> 8) % 28) << 52) & ~0x1FFFFFFFull;
    }
}
[[maybe_unused]] Case make(Rng& rng, uint32_t op) {
    static constexpr uint32_t kControl[] = {0x007F, 0x007F, 0x027F, 0x0C7F, 0x0E7F, 0x047F, 0x087F, 0x067F, 0x0A7F};
    Case c{op, kControl[rng.next() % std::size(kControl)], operand(rng), operand(rng)};
    if (op >= AddM32 && op <= DivRM32) c.b = rt::u32(float(d(operand(rng))));
    if (op == Load80) {
        const uint64_t r = rng.next();
        c.a = rng.next() | 1ull << 63;
        if (r & 1) c.a &= ~0x7FFull | (r >> 4 & 0x400);
        c.b = (r >> 20 & 0x8000) | (r & 6 ? 16383 - 40 + (r >> 8) % 80 : 16383 - 1100 + (r >> 8) % 2200);
    }
    if (op == Loads64) c.a = uint64_t(int64_t(rng.next()) >> (rng.next() & 63));
    if (op == Scale) c.b = std::bit_cast<uint64_t>(double(int64_t(rng.next() % 400) - 200) * 0.25);
    if (op >= Sin) {  // the sizes game code has
        c.cw = 0x007F;
        const auto of = [&](double size) {
            return std::bit_cast<uint64_t>(double(float(double(int64_t(rng.next())) * 0x1p-63 * size)));
        };
        static constexpr double kSizes[] = {0.01, 1, 3.5, 7, 100, 10000};
        c.a = of(op == Exp ? 1.0 : kSizes[rng.next() % 6]);
        c.b = of(kSizes[rng.next() % 6]);
        if (op == Log) c.a &= ~(1ull << 63);
    }
    return c;
}

// The answer's 80 bits as the double they are, if they are one.
enum class Kind { exact, rounded, range };
Kind as_double(const Answer& r, uint64_t& out) {
    const uint64_t sign = uint64_t(r.se >> 15 & 1) << 63;
    const int e = int(r.se & 0x7FFF);
    if (e == 0x7FFF) return out = sign | 0x7FF0000000000000ull | (r.mant >> 11 & 0xFFFFFFFFFFFFFull), r.mant & 0x7FF
        ? Kind::rounded : Kind::exact;
    if (!r.mant) return out = sign, Kind::exact;
    if (e < 16383 - 1022 || e > 16383 + 1023) return out = 0, Kind::range;
    out = (sign | uint64_t(e - 16383 + 1023) << 52 | (r.mant >> 11 & 0xFFFFFFFFFFFFFull)) +
          ((r.mant & 0x7FF) + (r.mant >> 11 & 1) > 0x400 ? 1 : 0);
    return r.mant & 0x7FF ? Kind::rounded : Kind::exact;
}
// The same in plain floats, where the lifted code's stretches in single precision take it: the answer's bits as a
// double's, or none where they leave it to the other way.
std::optional<uint64_t> single(const Case& c) {
    if (c.op > Div || !rt::x87_nearest24(c.cw)) return std::nullopt;
    const float a = float(d(c.a)), b = float(d(c.b));
    if (double(a) != d(c.a) || double(b) != d(c.b)) return std::nullopt;
    const float r = c.op == Add ? a + b : c.op == Sub ? a - b : c.op == Mul ? a * b : a / b;
    const bool taken = c.op == Mul ? rt::single_mul(r, a, b) : c.op == Div ? rt::single_div(r, a, b)
                                                                           : rt::single_add(r, a, b);
    return taken ? std::optional(std::bit_cast<uint64_t>(double(r))) : std::nullopt;
}
struct Tally {
    uint64_t cases = 0, same = 0, range = 0, failed = 0, near = 0;  // near: a transcendental whose double is another
    uint64_t singles = 0;                                           // done in plain floats as well
    uint64_t floats = 0;                                            // ... and whose float is another too
    double worst = 0;                                               // in units of the double's last place
};
int shown = 0;
void judge(const Case& c, const Answer& x, Tally& t) {
    const Answer o = lifted(c);
    ++t.cases;
    bool ok;
    if (c.op == Store32 || (c.op >= Int16 && c.op <= Int64) || c.op == Load80 || c.op == Loads64) {
        ok = x.mem == o.mem;
    } else {
        uint64_t v = 0;
        const Kind k = as_double(x, v);
        if (k == Kind::range) return void(++t.range);
        const bool codes = c.op == Compare || c.op == Classify || c.op == Remainder;
        ok = (k == Kind::exact || c.op >= Sin) && v == o.mem && (!codes || x.sw == o.sw);
        if (const auto f = single(c)) ++t.singles, ok = ok && *f == v;
        if (!ok && c.op >= Sin && d(v) == d(v) && d(o.mem) == d(o.mem)) {
            ++t.near;
            t.floats += float(d(v)) != float(d(o.mem));
            t.worst = std::fmax(t.worst, double(v > o.mem ? v - o.mem : o.mem - v));
            return;
        }
    }
    if (ok) return void(++t.same);
    ++t.failed;
    if (++shown <= 40)
        std::printf("  %-10s cw %04X a %016llX (%g) b %016llX (%g): "
                    "processor %04X:%016llX mem %llX codes %X, "
                    "ours %016llX codes %X\n", kNames[c.op], unsigned(c.cw),
                    (unsigned long long)c.a, d(c.a), (unsigned long long)c.b, d(c.b), unsigned(x.se),
                        (unsigned long long)x.mant, (unsigned long long)x.mem,
                    unsigned(x.sw), (unsigned long long)o.mem, unsigned(o.sw));
}
}  // namespace

int main(int argc, char** argv) {
    uint64_t count = 200000;
    const char *write = nullptr, *read = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--write") && i + 1 < argc) write = argv[++i];
        else if (!std::strcmp(argv[i], "--read") && i + 1 < argc) read = argv[++i];
        else count = std::strtoull(argv[i], nullptr, 10);
    }
    struct Record {
        Case c;
        Answer x;
    };
    Tally tally[kOps];
    if (read) {
        std::FILE* f = std::fopen(read, "rb");
        if (!f) return std::fprintf(stderr, "cannot read %s\n", read), 2;
        std::vector<Record> some(4096);
        while (const size_t n = std::fread(some.data(), sizeof(Record), some.size(), f))
            for (size_t k = 0; k < n; ++k)
                if (some[k].c.op < kOps) judge(some[k].c, some[k].x, tally[some[k].c.op]);
        std::fclose(f);
    } else {
#if defined(HAVE_X87)
        std::FILE* f = write ? std::fopen(write, "wb") : nullptr;
        Rng rng{0x1234567};
        for (uint32_t op = 0; op < kOps; ++op)
            for (uint64_t k = 0; k < count; ++k) {
                Record r{make(rng, op), {}};
                r.x = processor(r.c);
                judge(r.c, r.x, tally[op]);
                if (f) std::fwrite(&r, sizeof r, 1, f);
            }
        if (f) std::fclose(f);
#else
        (void)write, (void)count;
        std::fprintf(stderr, "this build has no x87 to ask: --read answers.bin\n");
        return 2;
#endif
    }
    uint64_t failed = 0;
    for (uint32_t op = 0; op < kOps; ++op) {
        const Tally& t = tally[op];
        std::printf("%-10s %9llu cases, %9llu the same, %7llu out of a double's range, %llu different", kNames[op],
            (unsigned long long)t.cases,
                    (unsigned long long)t.same, (unsigned long long)t.range, (unsigned long long)t.failed);
        if (op >= Sin) std::printf("; %llu another double (at most %.0f units in the last place), %llu another float",
            (unsigned long long)t.near, t.worst, (unsigned long long)t.floats);
        if (op <= Div) std::printf("; %llu in single precision too", (unsigned long long)t.singles);
        std::printf("\n");
        failed += t.failed;
    }
    return failed ? 1 : 0;
}
