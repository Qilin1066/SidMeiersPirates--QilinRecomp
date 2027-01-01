// crt_cases.hpp's results as text, the same from both programs: numbers by their bits.
#pragma once

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "crt_cases.hpp"

namespace qilin::cases {

using Bytes = std::vector<unsigned char>;

inline Bytes buffer(const Arg& a) {
    Bytes b;
    if (a.kind == Arg::out) return Bytes(size_t(a.bits), '#');
    for (const char ch : a.s) {
        b.push_back(static_cast<unsigned char>(ch));
        if (a.kind == Arg::wtext) b.push_back(0);
    }
    b.resize(b.size() + 24);
    return b;
}
inline void print_bytes(std::FILE* f, const Bytes& b) {
    // The '#'s and NULs at the end say nothing.
    size_t n = b.size();
    while (n && (b[n - 1] == '#' || (b[n - 1] == 0 && n > 1 && b[n - 2] == 0))) --n;
    std::fputc('"', f);
    for (size_t i = 0; i < n; ++i) {
        if (b[i] >= 32 && b[i] < 127) std::fputc(b[i], f);
        else std::fprintf(f, "\\%02x", unsigned(b[i]));
    }
    std::fputc('"', f);
}
inline unsigned long long bits_of(double d) {
    unsigned long long v = 0;
    std::memcpy(&v, &d, 8);
    return d != d ? 0x7FF8000000000000ull : v;  // a NaN is a NaN
}
inline void print(std::FILE* f, const char* name, Gives gives, std::initializer_list<Arg> args, unsigned r, double d,
                  int place, const std::vector<Bytes>& after) {
    std::fprintf(f, "%s(", name);
    for (const Arg& a : args) {
        if (a.kind == Arg::real) std::fprintf(f, "%016llx", bits_of(a.d));
        else if (a.kind == Arg::out) std::fprintf(f, "out");
        else if (a.kind == Arg::text || a.kind == Arg::wtext) print_bytes(f, Bytes(a.s.begin(), a.s.end()));
        else std::fprintf(f, "%llx", static_cast<unsigned long long>(a.bits));
        std::fputc(' ', f);
    }
    std::fprintf(f, ") = ");
    const int s = int(r);
    switch (gives) {
    case Gives::nothing: break;
    case Gives::word: std::fprintf(f, "%08x", r); break;
    case Gives::truth: std::fprintf(f, "%d", r != 0); break;
    case Gives::sign: std::fprintf(f, "%d", (s > 0) - (s < 0)); break;
    case Gives::real: std::fprintf(f, "%016llx", bits_of(d)); break;
    case Gives::place: std::fprintf(f, "%d", place); break;
    }
    for (const Bytes& b : after) std::fputc(' ', f), print_bytes(f, b);
    std::fputc('\n', f);
}
inline void print_real(std::FILE* f, const char* name, double a, double b, bool two, double r) {
    std::fprintf(f, "%s(%016llx", name, bits_of(a));
    if (two) std::fprintf(f, " %016llx", bits_of(b));
    std::fprintf(f, ") = %016llx\n", bits_of(r));
}
inline void print_long(std::FILE* f, double a, unsigned low, unsigned high) {
    std::fprintf(f, "_ftol(%016llx) = %08x%08x\n", bits_of(a), high, low);
}
inline std::vector<unsigned> sort_input(int n, int kind) {  // the low half is the key, the high one where it was
    std::vector<unsigned> v;
    unsigned x = 12345;
    for (int i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        const unsigned key = kind == 0   ? x >> 16 & 0x7FFF
                             : kind == 1 ? x >> 16 & 7
                             : kind == 2 ? unsigned(i)
                                         : unsigned(n - i);
        v.push_back(key | unsigned(i) << 16);
    }
    return v;
}
inline void print_sort(std::FILE* f, int n, int kind, const std::vector<unsigned>& v, int calls) {
    std::fprintf(f, "qsort(%d, %d): %d calls:", n, kind, calls);
    for (const unsigned x : v) std::fprintf(f, " %x", x);
    std::fputc('\n', f);
}
inline void print_search(std::FILE* f, int key, int n, int found, int calls) {
    std::fprintf(f, "bsearch(%d in %d) = %d, %d calls\n", key, n, found, calls);
}

}  // namespace qilin::cases
