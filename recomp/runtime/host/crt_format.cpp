// printf and scanf as MSVCR71 has them: three-digit exponents, no more than 17 digits of a number, "1.#INF", %I64,
// and %S for text of the other width. wsprintf, which is Windows' own, is the same without numbers with a fraction.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "crt.hpp"
#include "strf.hpp"

namespace qilin::host::win {
namespace {

// A number's first 17 digits without the zeros at their end, and where its point is: 0.d1d2... times 10^point.
struct Digits {
    std::string text;
    int point;
    bool minus;
};
Digits digits_of(double v) {
    const uint64_t bits = std::bit_cast<uint64_t>(v);
    Digits d{"", 0, (bits >> 63) != 0};
    if (std::isnan(v)) {
        const uint64_t fraction = bits & 0xFFFFFFFFFFFFFull;
        if (!(fraction >> 51)) return {"1#SNAN", 1, d.minus};
        return {d.minus && fraction == 0x8000000000000ull ? "1#IND" : "1#QNAN", 1, d.minus};
    }
    if (std::isinf(v)) return {"1#INF", 1, d.minus};
    if (v == 0) return {"", 0, false};  // MSVCR71 drops a zero's sign
    char text[64];
    std::snprintf(text, sizeof text, "%.16e", std::fabs(v));
    const char* exponent = std::strchr(text, 'e');
    // (Whatever the host's locale has for a point isn't a digit.)
    for (const char* p = text; p != exponent; ++p)
        if (*p >= '0' && *p <= '9') d.text += *p;
    d.point = std::atoi(exponent + 1) + 1;
    while (!d.text.empty() && d.text.back() == '0') d.text.pop_back();
    return d;
}
// To `count` digits, half up; what there are fewer of is zeros. MSVCR71 rounds "1#INF" so too, which makes "1.#J" of
// it at two decimals.
void round_to(Digits& d, int count) {
    if (count < 0) {
        d.text.clear();
        return;
    }
    const bool up = size_t(count) < d.text.size() && d.text[size_t(count)] >= '5';
    d.text.resize(size_t(count), '0');
    if (!up) return;
    size_t i = d.text.size();
    while (i > 0 && d.text[i - 1] == '9') d.text[--i] = '0';
    if (i > 0) {
        ++d.text[i - 1];
    } else {
        d.text.insert(d.text.begin(), '1');
        ++d.point;
    }
}

std::string fixed_text(Digits d, int precision, bool point) {
    round_to(d, d.point + precision);
    // Rounded away altogether, there is still a zero for each place.
    std::string whole = d.point > 0 ? d.text.substr(0, size_t(d.point)) : "0";
    std::string part =
        d.point > 0 ? d.text.substr(size_t(d.point)) : std::string(size_t(std::min(-d.point, precision)), '0') + d.text;
    part.resize(size_t(precision), '0');
    return whole + (precision || point ? "." : "") + part;
}
std::string exponent_text(Digits d, int precision, bool point, bool upper) {
    const bool zero = d.text.empty();
    round_to(d, precision + 1);
    d.text.resize(size_t(precision) + 1, '0');
    const int e = zero ? 0 : d.point - 1;
    return d.text.substr(0, 1) + (precision || point ? "." : "") + d.text.substr(1) +
           strf("%c%c%03d", upper ? 'E' : 'e', e < 0 ? '-' : '+', e < 0 ? -e : e);
}
std::string shortest_text(const Digits& d, int precision, bool all, bool upper) {
    if (!precision) precision = 1;
    Digits rounded = d;
    round_to(rounded, precision);
    const int magnitude = d.text.empty() ? -1 : rounded.point - 1;  // MSVCR71 counts zero as 0.0
    std::string text;
    if (magnitude < -4 || magnitude >= precision) text = exponent_text(d, precision - 1, all, upper);
    else text = fixed_text(d, std::max(0, precision - 1 - magnitude - (d.text.empty() && !all ? 1 : 0)), all);
    if (all) return text;
    const size_t e = text.find_first_of("eE"), end = e == std::string::npos ? text.size() : e;
    if (text.find('.') == std::string::npos) return text;
    size_t keep = end;
    while (keep > 0 && text[keep - 1] == '0') --keep;
    if (keep > 0 && text[keep - 1] == '.') --keep;
    return text.erase(keep, end - keep);
}

class Arguments {
public:
    Arguments(const rt::Context& c, uint32_t at) : c_(c), at_(at) {}
    uint32_t word() {
        at_ += 4;
        return ld32(c_, at_ - 4);
    }
    uint64_t pair() {
        const uint32_t low = word();
        return low | uint64_t(word()) << 32;
    }

private:
    const rt::Context& c_;
    uint32_t at_;
};

template <typename Char>
std::basic_string<Char> formatted(const rt::Context& c, std::basic_string_view<Char> pattern, uint32_t args) {
    using Text = std::basic_string<Char>;
    constexpr bool kWide = sizeof(Char) == 2;
    Arguments a(c, args);
    Text out;
    const auto widened = [](std::string_view s) { return Text(s.begin(), s.end()); };
    const auto at_end = [&](size_t i) { return i >= pattern.size(); };
    for (size_t i = 0; i < pattern.size();) {
        if (pattern[i] != '%') {
            out += pattern[i++];
            continue;
        }
        ++i;
        bool left = false, plus = false, space = false, other = false, zeros = false;
        for (; !at_end(i); ++i) {
            if (pattern[i] == '-') left = true;
            else if (pattern[i] == '+') plus = true;
            else if (pattern[i] == ' ') space = true;
            else if (pattern[i] == '#') other = true;
            else if (pattern[i] == '0') zeros = true;
            else break;
        }
        const auto number = [&] {
            int v = 0;
            for (; !at_end(i) && pattern[i] >= '0' && pattern[i] <= '9'; ++i)
                v = std::min(v * 10 + int(pattern[i] - '0'), 100000);
            return v;
        };
        int width = 0, precision = -1;
        if (!at_end(i) && pattern[i] == '*') {
            width = int32_t(a.word());
            ++i;
            if (width < 0) left = true, width = -width;
        } else {
            width = number();
        }
        if (!at_end(i) && pattern[i] == '.') {
            ++i;
            if (!at_end(i) && pattern[i] == '*') {
                precision = std::max(-1, int32_t(a.word()));
                ++i;
            } else {
                precision = number();
            }
        }
        bool is_short = false, is_long = false, is_64 = false;
        for (; !at_end(i); ++i) {
            const Char ch = pattern[i];
            if (ch == 'h') is_short = true;
            else if (ch == 'l' || ch == 'w') is_long = true;
            else if (ch == 'L') continue;
            else if (ch == 'I' && pattern.substr(i, 3) == widened("I64")) is_64 = true, i += 2;
            else if (ch == 'I' && pattern.substr(i, 3) == widened("I32")) i += 2;
            else if (ch == 'I') continue;
            else break;
        }
        if (at_end(i)) break;
        const Char type = pattern[i++];

        Text prefix, text;
        switch (type) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'p': {
            const bool is_signed = type == 'd' || type == 'i';
            uint64_t v = is_64 ? a.pair() : a.word();
            if (is_short) v = is_signed ? uint64_t(int64_t(int16_t(v))) : v & 0xFFFF;
            else if (!is_64 && is_signed) v = uint64_t(int64_t(int32_t(v)));
            if (type == 'p') precision = 8;
            if (is_signed) {
                if (int64_t(v) < 0) prefix += Char('-'), v = 0 - v;
                else if (plus) prefix += Char('+');
                else if (space) prefix += Char(' ');
            }
            if (precision >= 0) zeros = false;
            const uint32_t base = type == 'o' ? 8 : is_signed || type == 'u' ? 10 : 16;
            const char* figures = type == 'x' ? "0123456789abcdef" : "0123456789ABCDEF";
            if (other && base == 16 && v) prefix = widened(type == 'x' ? "0x" : "0X");
            for (; v; v /= base) text += Char(figures[v % base]);
            while (text.size() < size_t(precision < 0 ? 1 : precision)) text += Char('0');
            if (other && base == 8 && (text.empty() || text.back() != '0')) text += Char('0');
            std::reverse(text.begin(), text.end());
            break;
        }
        case 'e':
        case 'E':
        case 'f':
        case 'g':
        case 'G': {
            const Digits d = digits_of(std::bit_cast<double>(a.pair()));
            if (precision < 0) precision = 6;
            std::string s = type == 'f'                  ? fixed_text(d, precision, other)
                            : type == 'e' || type == 'E' ? exponent_text(d, precision, other, type == 'E')
                                                         : shortest_text(d, precision, other, type == 'G');
            if (d.minus) prefix += Char('-');
            else if (plus) prefix += Char('+');
            else if (space) prefix += Char(' ');
            text = widened(s);
            break;
        }
        case 'c':
        case 'C': {
            const bool wide = is_short ? false : is_long ? true : (type == 'C') != kWide;
            const uint32_t v = a.word();
            if constexpr (kWide) text = Text(1, wide ? Char(v) : Char(wide_of(uint8_t(v))));
            else text = Text(1, wide ? char(ansi_of(char16_t(v)).value_or('?')) : char(v));
            break;
        }
        case 's':
        case 'S': {
            const bool wide = is_short ? false : is_long ? true : (type == 'S') != kWide;
            const uint32_t at = a.word();
            const size_t most = precision < 0 ? SIZE_MAX : size_t(precision);
            if (!at) {
                text = widened(std::string_view("(null)").substr(0, std::min<size_t>(most, 6)));
            } else if (wide) {
                // No further than the precision: the text needn't end.
                for (size_t n = 0; n < most; ++n) {
                    const char16_t w = ld16(c, at + uint32_t(2 * n));
                    if (!w) break;
                    if constexpr (kWide) text += w;
                    else text += char(ansi_of(w).value_or('?'));
                }
            } else {
                for (size_t n = 0; n < most; ++n) {
                    const uint8_t b = ld8(c, at + uint32_t(n));
                    if (!b) break;
                    if constexpr (kWide) text += wide_of(b);
                    else text += char(b);
                }
            }
            break;
        }
        case 'n': {
            const uint32_t at = a.word();
            rt::Mem m = mem(c);
            if (is_short) rt::st16(m, at, uint16_t(out.size()), 0);
            else rt::st32(m, at, uint32_t(out.size()), 0);
            continue;
        }
        default:
            // Not a conversion: the character itself, as MSVCR71 writes it.
            out += type;
            continue;
        }
        const size_t length = prefix.size() + text.size();
        const size_t pad = size_t(width) > length ? size_t(width) - length : 0;
        if (!left && !zeros) out.append(pad, Char(' '));
        out += prefix;
        if (!left && zeros) out.append(pad, Char('0'));
        out += text;
        if (left) out.append(pad, Char(' '));
    }
    return out;
}

// ------------------------------------------------------------ printf's forms
uint32_t after(const rt::Context& c, int arguments) { return c.esp + 4 + 4 * uint32_t(arguments); }
void print(rt::Context& c, uint32_t pattern, uint32_t args) {
    const std::string text = format(c, text_at(c, pattern), args);
    put_text(c, arg(c, 0), text);
    ret(c, uint32_t(text.size()), 0);
}
void crt_sprintf(rt::Context& c) { print(c, arg(c, 1), after(c, 2)); }
void crt_vsprintf(rt::Context& c) { print(c, arg(c, 1), arg(c, 2)); }
// At most `count` characters, with no NUL when they fill it, and -1 when they don't fit.
void print_most(rt::Context& c, uint32_t args) {
    const uint32_t out = arg(c, 0), count = arg(c, 1);
    const std::string text = format(c, text_at(c, arg(c, 2)), args);
    const size_t n = std::min<size_t>(count, text.size());
    if (n) std::memcpy(range(c, out, n), text.data(), n);
    if (n < count) st8(c, out + uint32_t(n), 0);
    ret(c, text.size() > count ? 0xFFFFFFFFu : uint32_t(text.size()), 0);
}
void crt_snprintf(rt::Context& c) { print_most(c, after(c, 3)); }
void crt_vsnprintf(rt::Context& c) { print_most(c, arg(c, 3)); }
void print_wide(rt::Context& c, uint32_t args) {
    const std::u16string text = format_wide(c, guest_wide(c, arg(c, 1)), args);
    const uint32_t out = arg(c, 0);
    for (size_t i = 0; i <= text.size(); ++i) st16(c, out + uint32_t(2 * i), i < text.size() ? text[i] : uint16_t(0));
    ret(c, uint32_t(text.size()), 0);
}
void crt_swprintf(rt::Context& c) { print_wide(c, after(c, 2)); }
void crt_vswprintf(rt::Context& c) { print_wide(c, arg(c, 2)); }
void wsprintf(rt::Context& c) {
    std::string text = format(c, text_at(c, arg(c, 1)), after(c, 2));
    text.resize(std::min<size_t>(text.size(), 1024));
    put_text(c, arg(c, 0), text);
    ret(c, uint32_t(text.size()), 0);
}

// ------------------------------------------------------------ sscanf
void crt_sscanf(rt::Context& c) {
    const std::string_view in = text_at(c, arg(c, 0)), pattern = text_at(c, arg(c, 1));
    Arguments a(c, after(c, 2));
    size_t at = 0;
    uint32_t stored = 0;
    const auto space = [](char ch) { return (crt_type(uint8_t(ch)) & kSpace) != 0; };
    const auto skip = [&] {
        while (at < in.size() && space(in[at])) ++at;
    };
    bool ended = false, dropped_one = false;  // the text ran out before a conversion; a %* had its match
    for (size_t i = 0; i < pattern.size();) {
        const char ch = pattern[i];
        if (space(ch)) {
            while (i < pattern.size() && space(pattern[i])) ++i;
            skip();
            continue;
        }
        if (ch != '%' || (i + 1 < pattern.size() && pattern[i + 1] == '%')) {
            i += ch == '%' ? 2 : 1;
            if (at >= in.size()) {
                ended = true;
                break;
            }
            if (in[at] != ch) break;
            ++at;
            continue;
        }
        ++i;
        bool dropped = false, is_short = false, is_long = false, is_64 = false;
        size_t width = 0;
        if (i < pattern.size() && pattern[i] == '*') dropped = true, ++i;
        for (; i < pattern.size() && pattern[i] >= '0' && pattern[i] <= '9'; ++i)
            width = width * 10 + size_t(pattern[i] - '0');
        for (; i < pattern.size(); ++i) {
            if (pattern[i] == 'h') is_short = true;
            else if (pattern[i] == 'l' || pattern[i] == 'L' || pattern[i] == 'w') is_long = true;
            else if (pattern.substr(i, 3) == "I64") is_64 = true, i += 2;
            else break;
        }
        if (i >= pattern.size()) break;
        const char type = pattern[i++];
        if (type == 'n') {
            if (!dropped) st32(c, a.word(), uint32_t(at));
            continue;
        }
        if (type != 'c' && type != '[') skip();
        if (at >= in.size()) {
            ended = true;
            break;
        }
        const std::string_view rest = in.substr(at, width ? width : std::string_view::npos);
        if (type == 'd' || type == 'i' || type == 'u' || type == 'x' || type == 'X' || type == 'o') {
            size_t n = 0;
            const bool minus = rest[0] == '-';
            if (rest[0] == '-' || rest[0] == '+') ++n;
            uint32_t base = type == 'o' ? 8 : type == 'x' || type == 'X' ? 16 : 10;
            bool any = false;
            if ((base == 16 || type == 'i') && n < rest.size() && rest[n] == '0') {
                any = true;
                ++n;
                if (n < rest.size() && (rest[n] == 'x' || rest[n] == 'X')) base = 16, ++n, any = false;
                else if (type == 'i') base = 8;
            }
            uint64_t v = 0;
            for (; n < rest.size(); ++n) {
                const char d = rest[n];
                const uint32_t figure = d >= '0' && d <= '9'   ? uint32_t(d - '0')
                                        : d >= 'a' && d <= 'f' ? uint32_t(d - 'a' + 10)
                                        : d >= 'A' && d <= 'F' ? uint32_t(d - 'A' + 10)
                                                               : 99;
                if (figure >= base) break;
                v = v * base + figure;
                any = true;
            }
            if (!any) {
                ended = at + n >= in.size();
                break;
            }
            at += n;
            if (minus) v = 0 - v;
            dropped_one = dropped_one || dropped;
            if (dropped) continue;
            const uint32_t out = a.word();
            if (is_64) put64(c, out, v);
            else if (is_short) st16(c, out, uint16_t(v));
            else st32(c, out, uint32_t(v));
        } else if (type == 'f' || type == 'e' || type == 'E' || type == 'g' || type == 'G') {
            size_t n = 0;
            // (atof's d for an exponent isn't scanf's.)
            const double v = parse_double(rest.substr(0, rest.find_first_of("dD")), &n);
            if (!n) {
                const size_t stray = rest.find_first_not_of("+-.");
                ended = stray == std::string_view::npos;
                break;
            }
            // An exponent's letter and sign are read even if no number follows.
            if (n < rest.size() && (rest[n] == 'e' || rest[n] == 'E')) {
                ++n;
                if (n < rest.size() && (rest[n] == '-' || rest[n] == '+')) ++n;
            }
            at += n;
            dropped_one = dropped_one || dropped;
            if (dropped) continue;
            const uint32_t out = a.word();
            if (is_long) put64(c, out, std::bit_cast<uint64_t>(v));
            else st32(c, out, std::bit_cast<uint32_t>(float(v)));
        } else if (type == 's' || type == 'c' || type == '[') {
            if (is_long) stop(c, "sscanf of wide text isn't implemented");
            std::array<bool, 256> wanted{};
            if (type == '[') {
                const bool none = i < pattern.size() && pattern[i] == '^';
                if (none) ++i;
                wanted.fill(none);
                for (bool first = true; i < pattern.size() && (first || pattern[i] != ']'); first = false, ++i) {
                    uint8_t from = uint8_t(pattern[i]), to = from;
                    if (i + 2 < pattern.size() && pattern[i + 1] == '-' && pattern[i + 2] != ']') {
                        to = uint8_t(pattern[i + 2]);
                        i += 2;
                        if (to < from) std::swap(from, to);
                    }
                    for (uint32_t k = from; k <= to; ++k) wanted[k] = !none;
                }
                ++i;
            }
            const size_t most = type == 'c' && !width ? 1 : rest.size();
            size_t n = 0;
            while (n < most && (type == 'c' || (type == 's' ? !space(rest[n]) : wanted[uint8_t(rest[n])]))) ++n;
            if (!n) break;
            at += n;
            dropped_one = dropped_one || dropped;
            if (dropped) continue;
            const uint32_t out = a.word();
            std::memcpy(range(c, out, n + 1), rest.data(), n);
            if (type != 'c') st8(c, out + uint32_t(n), 0);
        } else {
            stop(c, strf("sscanf of %%%c isn't implemented", type));
        }
        ++stored;
    }
    ret(c, ended && !stored && !dropped_one ? 0xFFFFFFFFu : stored, 0);
}

}  // namespace

std::string format(const rt::Context& c, std::string_view pattern, uint32_t args) {
    return formatted<char>(c, pattern, args);
}
std::u16string format_wide(const rt::Context& c, std::u16string_view pattern, uint32_t args) {
    return formatted<char16_t>(c, pattern, args);
}

void register_crt_format() {
    static constexpr Import crt[] = {
        {"sprintf", crt_sprintf},      {"vsprintf", crt_vsprintf}, {"_snprintf", crt_snprintf},
        {"_vsnprintf", crt_vsnprintf}, {"swprintf", crt_swprintf}, {"vswprintf", crt_vswprintf},
        {"sscanf", crt_sscanf},
    };
    register_imports("msvcr71.dll", crt);
    static constexpr Import user[] = {{"wsprintfA", wsprintf}};
    register_imports("user32.dll", user);
}

}  // namespace qilin::host::win
