// Calls of the C runtime with arguments that tell one implementation from another. winhost_tests runs them through the
// natives and prints each with its result; a 32-bit program running the same list through the real MSVCR71.DLL prints
// what that gives, and the two are compared (winhost_tests --cases FILE).
//
// `Api` has: text(words, doubles and strings in order), and the results as lines. An argument is a word, a 64-bit
// number, a double, a string, or `Out` (a buffer of that many bytes, printed afterwards up to its first `show`).
#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>

namespace qilin::cases {

struct Arg {
    enum Kind { word, wide, real, text, out, wtext } kind;
    uint64_t bits = 0;
    double d = 0;
    std::string s;
    Arg(int v) : kind(word), bits(uint32_t(v)) {}
    Arg(uint32_t v) : kind(word), bits(v) {}
    Arg(long long v) : kind(wide), bits(uint64_t(v)) {}
    Arg(double v) : kind(real), d(v) {}
    Arg(const char* v) : kind(text), s(v) {}
};
inline Arg Out(uint32_t bytes) {  // filled with '#'
    Arg a(bytes);
    a.kind = Arg::out;
    return a;
}
inline Arg Wide(const char* v) {
    Arg a(v);
    a.kind = Arg::wtext;
    return a;
}
enum class Gives { nothing, word, truth, sign, real, place };  // place: of a pointer in the first string or buffer

template <class Api>
void run(Api& api) {
    using G = Gives;
    const double numbers[] = {0.0,
                              -0.0,
                              1.0,
                              -1.0,
                              0.5,
                              1.5,
                              2.5,
                              0.05,
                              0.125,
                              9.995,
                              99.5,
                              999999.5,
                              1234567.0,
                              1e10,
                              1e15,
                              1e16,
                              1e17,
                              1e21,
                              1e22,
                              1e23,
                              1.0 / 3,
                              2.0 / 3,
                              123456.789,
                              1e-4,
                              1e-5,
                              0.00012345,
                              3.14159265358979,
                              1e100,
                              1e300,
                              1.7976931348623157e308,
                              2.2250738585072014e-308,
                              5e-324,
                              4.35,
                              0.1,
                              0.7,
                              1.005,
                              8.5,
                              1e-10};
    const char* real_formats[] = {"%f",  "%.0f", "%.1f",  "%.2f",  "%.3f",  "%10.2f", "%-10.2f|", "%010.3f",
                                  "%+f", "% f",  "%#.0f", "%e",    "%.0e",  "%.3E",   "%g",       "%.3g",
                                  "%#g", "%G",   "%.10g", "%.17g", "%.20f", "%.15f",  "%.18e"};
    for (const char* f : real_formats)
        for (const double v : numbers) api.call("sprintf", G::word, {Out(400), f, v});
    for (const char* f : {"%f", "%.0f", "%.2f", "%e", "%g", "%.1g", "%#.0f", "%08.2f"})
        for (const double v : {-0.001, -0.004, -0.005, -0.006, -0.49, -0.5, -0.51, -1.5, -99.995, -1e-20})
            api.call("sprintf", G::word, {Out(400), f, v});
    const double zero = api.zero();
    for (const char* f : {"%f", "%.0f", "%.2f", "%.3f", "%.7f", "%e", "%g", "%.1g", "%10g", "%010f", "%+f", "%G"})
        for (const double v : {1 / zero, -1 / zero, zero / zero}) api.call("sprintf", G::word, {Out(400), f, v});
    const char* int_formats[] = {"%d",  "%i",  "%u",   "%x",    "%X",      "%o",   "%5d",   "%-5d|", "%05d",
                                 "%+d", "% d", "%.3d", "%8.3d", "%-8.3x|", "%#x",  "%#o",   "%08x",  "%#08X",
                                 "%p",  "%c",  "%hd",  "%hu",   "%ld",     "%.0d", "%+05d", "%03d"};
    for (const char* f : int_formats)
        for (const int v : {0, 1, -1, 42, 255, -32769, 0x7FFFFFFF, int(0x80000000u), 65})
            api.call("sprintf", G::word, {Out(200), f, v});
    for (const char* f : {"%I64d", "%I64u", "%I64x", "%020I64d", "%I64X", "%I64o"})
        for (const long long v : {0LL, -1LL, 1234567890123LL, -9223372036854775807LL - 1})
            api.call("sprintf", G::word, {Out(200), f, v});
    for (const char* f : {"%s", "%10s", "%-10s|", "%.3s", "%10.2s|", "%010s", "%hs", "%.0s|"})
        for (const char* v : {"", "a", "Pirates!",
                              "Ma\xF1"
                              "ana y m\xE1s"})
            api.call("sprintf", G::word, {Out(200), f, v});
    api.call("sprintf", G::word, {Out(200), "%*d|%-*d|%.*f", 6, 42, 7, -3, 2, 1.005});
    api.call("sprintf", G::word, {Out(200), "%*d|", -6, 42});
    api.call("sprintf", G::word, {Out(200), "100%% %c%c %y %", 'a', 'b'});
    api.call("sprintf", G::word, {Out(200), "%S|%ws|%ls|%5S", Wide("wide"), Wide("more"), Wide("again"), Wide("ab")});
    api.call("sprintf", G::word, {Out(200), "%s", 0});
    api.call("sprintf", G::word, {Out(200), "%d %s %5.1f %c", 7, "ships", 12.25, 'x'});
    api.call("_snprintf", G::word, {Out(20), 5, "%s", "abcdefgh"});
    api.call("_snprintf", G::word, {Out(20), 5, "%s", "abcde"});
    api.call("_snprintf", G::word, {Out(20), 5, "%s", "abcd"});
    api.call("_snprintf", G::word, {Out(20), 0, "%s", "abcd"});
    api.call("swprintf", G::word, {Out(200), Wide("%s %d %S %.2f"), Wide("wide"), 12, "narrow", 1.25});

    for (const char* s : {"0",
                          "1",
                          "-1",
                          "+3.5",
                          "  42.25abc",
                          "1e5",
                          "1e+",
                          "1e",
                          "1d3",
                          "1D-3",
                          ".5",
                          "5.",
                          ".",
                          "-",
                          "",
                          "abc",
                          "inf",
                          "nan",
                          "1e400",
                          "-1e400",
                          "1e-400",
                          "4.9e-324",
                          "2.4e-324",
                          "1.7976931348623157e308",
                          "1.7976931348623159e308",
                          "0.1",
                          "123456789012345678901234567890",
                          "0.000000000000000000000000000001234567890123456789",
                          "9007199254740993",
                          "9007199254740992.5",
                          "0x10",
                          "\t\n 7",
                          "1.2.3",
                          "3,5",
                          "8.5e0005",
                          "1e-7",
                          "2.2250738585072011e-308",
                          "1.00000000000000011102230246251565404",
                          "179769313486231580793728971405301e277"})
        api.call("atof", G::real, {s});
    for (const char* s : {"0", "-1", "  77x", "2147483647", "2147483648", "-2147483649", "99999999999", "+5", "+-5",
                          "0x1F", "", "\n12"})
        api.call("atoi", G::word, {s});
    for (const char* s : {"12", " -7q", "4294967296"}) api.call("_wtoi", G::word, {Wide(s)});
    for (const int v : {0, 5, -5, 255, int(0x80000000u)})
        for (const int base : {2, 8, 10, 16, 36}) api.call("_itoa", G::place, {v, Out(40), base});

    struct Scan {
        const char *s, *f;
    };
    const Scan scans[] = {{"12 -7 abc", "%d %d %s"},
                          {"12,13,14", "%d,%d,%d"},
                          {"0x1f 077 9", "%i %i %i"},
                          {"ff 77 12", "%x %o %u"},
                          {"1.5 2.5e3", "%f %lf"},
                          {"abcdef", "%3s%n%s"},
                          {"abcdef", "%2c%c"},
                          {"hello world", "%[a-l]%s"},
                          {"hello world", "%[^ ] %s"},
                          {"]x-", "%[]x-]"},
                          {"  5", "%*d%d"},
                          {"5 6", "%*d%d"},
                          {"", "%d"},
                          {"x", "%d"},
                          {"12", "%1d%1d%1d"},
                          {"-", "%d"},
                          {"70000", "%hd"},
                          {"5%6", "%d%%%d"},
                          {"1e5x", "%lf%c"},
                          {"1.5.5", "%lf%lf"},
                          {"7 ", "%d%c"},
                          {"a b", "%c%c%c"},
                          {"key = value", "%s = %s"},
                          {"1234567890123", "%I64d"},
                          {"1e", "%lf"},
                          {"-", "%lf"},
                          {"+", "%x"},
                          {"0x", "%x"},
                          {"0x", "%i"},
                          {".", "%f"},
                          {"-.", "%f"},
                          {"1e-", "%f%s"},
                          {"3 -", "%*d %d"},
                          {"a", "%*c%c"},
                          {"ab", "b"},
                          {"  ", "%s"},
                          {"  ", " "},
                          {"12abc", "%5x%s"},
                          {"08", "%i%s"},
                          {"1d3", "%f%s"},
                          {"2ex", "%f%s"},
                          {"3.5E+", "%f%s"}};
    for (const Scan& t : scans)
        api.call("sscanf", G::word, {t.s, t.f, Out(24), Out(24), Out(24)});

    const char* words[] = {"",      "a",  "A",  "abc", "ABC", "abd",       "ab",        "Zebra",
                           "zebra", "_x", "a_", "aZ",  "[",   "\xE9t\xE9", "\xC9T\xC9", "abcabc"};
    for (const char* a : words)
        for (const char* b : words) {
            for (const char* f : {"_stricmp", "_strcmpi"}) api.call(f, G::word, {a, b});
            api.call("strncmp", G::sign, {a, b, 2});
            api.call("_strnicmp", G::word, {a, b, 2});
            api.call("strstr", G::place, {a, b});
            api.call("strpbrk", G::place, {a, b});
        }
    for (const char* a : words) {
        for (const int ch : {97, 98, 0, 0xE9, 122}) {
            api.call("strchr", G::place, {a, ch});
            api.call("strrchr", G::place, {a, ch});
        }
        api.call("_strnset", G::place, {a, '*', 2});
        api.call("_strupr", G::place, {a});
        api.call("_strlwr", G::place, {a});
        api.call("strncpy", G::place, {Out(12), a, 5});
        api.call("wcslen", G::word, {Wide(a)});
        api.call("wcsncmp", G::sign, {Wide(a), Wide("abx"), 3});
    }
    api.call("strncat", G::place, {"abc\0__________", "defgh", 0});
    for (int pass = 0; pass < 2; ++pass) {
        for (const char* f : {"isalpha", "isupper", "islower", "isdigit", "isxdigit", "isspace", "ispunct", "isalnum",
                              "isprint", "toupper", "tolower"})
            for (int ch = -1; ch < 256; ++ch) api.call(f, f[0] == 'i' ? G::truth : G::word, {ch});
        for (const char* l : {"", "C", "xyzzy", "English"}) api.call("setlocale", G::truth, {2, l});  // LC_CTYPE
        api.call("setlocale", G::truth, {2, ""});
        for (const char* a : words) api.call("_strupr", G::place, {a}), api.call("_stricmp", G::word, {a, "\xC9T\xC9"});
    }
    api.call("setlocale", G::truth, {2, "C"});

    for (const char* p :
         {"C:\\Pirates\\Assets\\x.wav", "x.wav", "a.b\\c", "C:x", "\\a\\b\\", "", "a/b/c.d.e", ".hidden", "D:\\"})
        api.call("_splitpath", G::nothing, {p, Out(4), Out(40), Out(40), Out(40)});
    api.call("_makepath", G::nothing, {Out(80), "C", "\\a\\b", "name", "ext"});
    api.call("_makepath", G::nothing, {Out(80), "C:", "a/b/", "name", ".ext"});
    api.call("_makepath", G::nothing, {Out(80), "", "", "name", ""});
    api.call("_makepath", G::nothing, {Out(80), 0, 0, "name", 0});

    const double reals[] = {0.0,  -0.0,     0.1,  -0.1,   0.5,   -0.5,   1.0, -1.0,    1.5,  -2.5,     3.0,
                            10.0, 0.999999, 1e-9, 100.25, 700.0, -745.0, 1e6, -1e-300, 20.5, 0.3333333};
    for (const double v : reals) {
        for (const char* f : {"floor", "ceil"}) api.call(f, G::real, {v});
        for (const char* f : {"_finite", "_isnan", "_fpclass"}) api.call(f, G::word, {v});
        api.call("modf", G::real, {v, Out(8)});
        api.call("ldexp", G::real, {v, 3}), api.call("ldexp", G::real, {v, -1080}),
            api.call("ldexp", G::real, {v, 1020});
        for (const char* f : {"_CIacos", "_CIasin", "_CIexp", "_CIsinh", "_CIcosh", "_CItanh"}) api.stack(f, v);
        api.ftol(v), api.ftol(v * 4294967296.0);
        for (const double w : reals) api.stack2("_CIpow", v, w), api.stack2("_CIfmod", v, w);
    }
    for (double v = -3.0; v < 3.0; v += 0.0371)
        for (const char* f : {"_CIacos", "_CIasin", "_CIexp", "_CIsinh", "_CIcosh", "_CItanh"}) api.stack(f, v);
    for (int i = 1; i < 300; ++i) api.stack2("_CIpow", i * 0.137, (i % 13) * 0.61 - 3);
    for (const double v : {1 / zero, -1 / zero, zero / zero}) {
        for (const char* f : {"floor", "ceil"}) api.call(f, G::real, {v});
        for (const char* f : {"_finite", "_isnan", "_fpclass"}) api.call(f, G::word, {v});
        for (const char* f : {"_CIexp", "_CItanh", "_CIcosh"}) api.stack(f, v);
        for (const double w : {0.0, 2.0, -3.0, 0.5}) api.stack2("_CIpow", v, w), api.stack2("_CIpow", w, v);
    }
    api.call("srand", G::nothing, {1});
    for (int i = 0; i < 20; ++i) api.call("rand", G::word, {});
    api.call("srand", G::nothing, {12345});
    for (int i = 0; i < 20; ++i) api.call("rand", G::word, {});
    // The order qsort leaves equal elements in, and which calls it makes.
    for (const int n : {0, 1, 2, 7, 8, 9, 10, 25, 200, 1000})
        for (const int kind : {0, 1, 2, 3}) api.sort(n, kind);
    for (const int key : {0, 1, 2, 3, 50, 99, 100}) api.search(key, 50), api.search(key, 7);
    for (const uint32_t mask : {0u, 0x30000u, 0x300u, 0x8001Fu, 0xFFFFFFFFu})
        for (const uint32_t value : {0x9001Fu, 0xB001Fu, 0x9011Fu, 0x9031Fu}) {
            api.call("_control87", G::word, {value, mask});
            api.call("_controlfp", G::word, {value, mask});
        }
    api.call("_control87", G::word, {0x9001Fu, 0xFFFFFu});
}

}  // namespace qilin::cases
