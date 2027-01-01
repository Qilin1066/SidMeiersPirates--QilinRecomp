// msvcr71's strings, characters and the conversions between numbers and text.
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <map>

#include "crt.hpp"
#include "sched.hpp"
#include "strf.hpp"

namespace qilin::host::win {
namespace {

// ------------------------------------------------------------ locales: "C", and the system's (code page 1252), which
// differ in LC_CTYPE alone: both have a decimal point
constexpr const char* kSystemLocale = "English_United States.1252";
constexpr const char* kCategories[] = {"", "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME"};
std::array<bool, 6> g_system{};  // by category; [0] isn't used
bool g_1252 = false;             // g_system[LC_CTYPE]

std::string locale_name(uint32_t category) {
    const auto one = [](uint32_t i) { return g_system[i] ? kSystemLocale : "C"; };
    if (category) return one(category);
    if (std::all_of(g_system.begin() + 1, g_system.end(), [](bool s) { return s == g_system[1]; })) return one(1);
    std::string all;
    for (uint32_t i = 1; i < 6; ++i) all += (i > 1 ? ";" : "") + std::string(kCategories[i]) + "=" + one(i);
    return all;
}
std::optional<bool> is_system(std::string_view name) {
    if (name == "C") return false;
    if (name.empty() || name == ".1252" || same_name(name, kSystemLocale) || same_name(name, "English") ||
        same_name(name, "English_United States") || same_name(name, "us"))
        return true;
    return std::nullopt;
}
void crt_setlocale(rt::Context& c) {
    const uint32_t category = arg(c, 0), name = arg(c, 1);
    static uint32_t answer = 0;
    if (!answer) answer = guest_alloc(256);
    if (category > 5) return ret(c, 0, 0);
    if (name) {
        const std::string asked = guest_string(c, name);
        std::array<bool, 6> next = g_system;
        if (category == 0 && asked.starts_with("LC_")) {
            for (size_t at = 0; at < asked.size();) {
                const size_t end = std::min(asked.find(';', at), asked.size());
                const std::string part = asked.substr(at, end - at);
                at = end + 1;
                const size_t equals = part.find('=');
                for (uint32_t i = 1; i < 6 && equals != std::string::npos; ++i) {
                    if (part.compare(0, equals, kCategories[i]) != 0) continue;
                    const auto s = is_system(part.substr(equals + 1));
                    if (!s) return ret(c, 0, 0);
                    next[i] = *s;
                }
            }
        } else {
            const auto s = is_system(asked);
            if (!s) {
                warn("setlocale: no locale \"%s\"\n", asked.c_str());
                return ret(c, 0, 0);
            }
            for (uint32_t i = 1; i < 6; ++i)
                if (!category || category == i) next[i] = *s;
        }
        g_system = next;
        g_1252 = next[2];
    }
    put_text(c, answer, locale_name(category));
    ret(c, answer, 0);
}

// ------------------------------------------------------------ characters
template <uint16_t Mask>
void is_type(rt::Context& c) {
    ret(c, crt_type(int32_t(arg(c, 0))) & Mask, 0);
}
constexpr uint16_t kAlpha = kLetter | kUpper | kLower;
void crt_tolower(rt::Context& c) {
    const uint32_t ch = arg(c, 0);
    const bool ascii = ch < 128 || !g_1252;
    ret(c, ascii ? (ch >= 'A' && ch <= 'Z' ? ch + 32 : ch) : lower_ansi(uint8_t(ch)), 0);
}
void crt_toupper(rt::Context& c) {
    const uint32_t ch = arg(c, 0);
    const bool ascii = ch < 128 || !g_1252;
    ret(c, ascii ? (ch >= 'a' && ch <= 'z' ? ch - 32 : ch) : upper_ansi(uint8_t(ch)), 0);
}
void crt_iswdigit(rt::Context& c) {
    const uint32_t ch = arg(c, 0) & 0xFFFF;
    // Unicode's digits of value 1 to 3 written small are digits for Windows too.
    ret(c, (ch >= '0' && ch <= '9') || ch == 0xB2 || ch == 0xB3 || ch == 0xB9 ? 4 : 0, 0);
}
void crt_ismbblead(rt::Context& c) { ret(c, 0, 0); }

// ------------------------------------------------------------ comparisons
template <typename Map>
int32_t compare(const uint8_t* a, const uint8_t* b, uint32_t n, Map map) {
    for (uint32_t i = 0; i < n; ++i) {
        const int x = map(a[i]), y = map(b[i]);
        if (x != y) return x - y;
        if (!x) break;
    }
    return 0;
}
// In the "C" locale MSVCR71's assembly answers with -1, 0 or 1; otherwise it is the difference.
int32_t compare_any_case(const uint8_t* a, const uint8_t* b, uint32_t n) {
    if (g_1252) return compare(a, b, n, [](uint8_t ch) { return lower_ansi(ch); });
    const int32_t d = compare(a, b, n, [](uint8_t ch) { return uint8_t(ch - 'A') < 26 ? uint8_t(ch + 32) : ch; });
    return d < 0 ? -1 : d > 0;
}
void crt_stricmp(rt::Context& c) {
    ret(c, uint32_t(compare_any_case(range(c, arg(c, 0), 1), range(c, arg(c, 1), 1), 0xFFFFFFFFu)), 0);
}
void crt_strnicmp(rt::Context& c) {
    const uint32_t n = arg(c, 2);
    ret(c, n ? uint32_t(compare_any_case(range(c, arg(c, 0), 1), range(c, arg(c, 1), 1), n)) : 0, 0);
}
void crt_strncmp(rt::Context& c) {
    const uint32_t n = arg(c, 2);
    ret(c, n ? uint32_t(compare(range(c, arg(c, 0), 1), range(c, arg(c, 1), 1), n, [](uint8_t ch) { return ch; })) : 0,
        0);
}
void crt_wcsncmp(rt::Context& c) {
    const uint32_t a = arg(c, 0), b = arg(c, 1), n = arg(c, 2);
    for (uint32_t i = 0; i < n; ++i) {
        const int32_t x = ld16(c, a + 2 * i), y = ld16(c, b + 2 * i);
        if (x != y) return ret(c, uint32_t(x - y), 0);
        if (!x) break;
    }
    ret(c, 0, 0);
}

// ------------------------------------------------------------ searches and copies
uint32_t found(const rt::Context& c, const void* p) { return p ? uint32_t(static_cast<const uint8_t*>(p) - c.mem) : 0; }
void crt_strchr(rt::Context& c) {
    ret(c, found(c, std::strchr(reinterpret_cast<const char*>(range(c, arg(c, 0), 1)), int(uint8_t(arg(c, 1))))), 0);
}
void crt_strrchr(rt::Context& c) {
    ret(c, found(c, std::strrchr(reinterpret_cast<const char*>(range(c, arg(c, 0), 1)), int(uint8_t(arg(c, 1))))), 0);
}
void crt_strstr(rt::Context& c) {
    ret(c, found(c, std::strstr(text_at(c, arg(c, 0)).data(), text_at(c, arg(c, 1)).data())), 0);
}
void crt_strpbrk(rt::Context& c) {
    ret(c, found(c, std::strpbrk(text_at(c, arg(c, 0)).data(), text_at(c, arg(c, 1)).data())), 0);
}
void crt_strlen(rt::Context& c) { ret(c, uint32_t(text_at(c, arg(c, 0)).size()), 0); }
void crt_strtok(rt::Context& c) {
    const std::string_view apart = text_at(c, arg(c, 1));
    ThreadData& t = thread_data(c);
    uint32_t at = arg(c, 0) ? arg(c, 0) : t.token;
    if (!at) return ret(c, 0, 0);
    const auto is_apart = [&](uint8_t ch) { return apart.find(char(ch)) != std::string_view::npos; };
    while (ld8(c, at) && is_apart(ld8(c, at))) ++at;
    const uint32_t token = at;
    while (ld8(c, at) && !is_apart(ld8(c, at))) ++at;
    if (at != token && ld8(c, at)) st8(c, at++, 0);
    t.token = at;
    ret(c, at == token ? 0 : token, 0);
}
void crt_strncpy(rt::Context& c) {
    const uint32_t to = arg(c, 0), from = arg(c, 1), n = arg(c, 2);
    uint8_t* d = range(c, to, n);
    uint32_t i = 0;
    for (uint8_t ch; i < n && (ch = ld8(c, from + i)) != 0; ++i) d[i] = ch;
    std::memset(d + i, 0, n - i);
    ret(c, to, 0);
}
void crt_strncat(rt::Context& c) {
    const uint32_t to = arg(c, 0), from = arg(c, 1), n = arg(c, 2);
    uint32_t end = to + uint32_t(text_at(c, to).size()), i = 0;
    for (uint8_t ch; i < n && (ch = ld8(c, from + i)) != 0; ++i) st8(c, end++, ch);
    st8(c, end, 0);
    ret(c, to, 0);
}
void crt_strnset(rt::Context& c) {
    const uint32_t at = arg(c, 0), n = arg(c, 2);
    for (uint32_t i = 0; i < n && ld8(c, at + i); ++i) st8(c, at + i, uint8_t(arg(c, 1)));
    ret(c, at, 0);
}
void crt_strdup(rt::Context& c) {
    const uint32_t from = arg(c, 0);
    if (!from) return ret(c, 0, 0);
    const std::string_view text = text_at(c, from);
    const uint32_t to = heap_alloc(uint32_t(text.size() + 1));
    if (to) std::memcpy(at(c, to), text.data(), text.size() + 1);
    ret(c, to, 0);
}
void crt_strlwr(rt::Context& c) {
    const uint32_t s = arg(c, 0);
    for (uint8_t* p = range(c, s, 1); *p; ++p) *p = crt_lower(*p);
    ret(c, s, 0);
}
void crt_strupr(rt::Context& c) {
    const uint32_t s = arg(c, 0);
    for (uint8_t* p = range(c, s, 1); *p; ++p) *p = crt_upper(*p);
    ret(c, s, 0);
}
void crt_memmove(rt::Context& c) {
    const uint32_t to = arg(c, 0), n = arg(c, 2);
    if (n) std::memmove(range(c, to, n), range(c, arg(c, 1), n), n);
    ret(c, to, 0);
}
void crt_memset(rt::Context& c) {
    const uint32_t to = arg(c, 0), n = arg(c, 2);
    if (n) std::memset(range(c, to, n), int(arg(c, 1) & 0xFF), n);
    ret(c, to, 0);
}
void crt_wcslen(rt::Context& c) {
    const uint32_t s = arg(c, 0);
    uint32_t n = 0;
    while (ld16(c, s + 2 * n)) ++n;
    ret(c, n, 0);
}
void crt_wcschr(rt::Context& c) {
    const uint16_t want = uint16_t(arg(c, 1));
    for (uint32_t at = arg(c, 0);; at += 2) {
        const uint16_t ch = ld16(c, at);
        if (ch == want) return ret(c, at, 0);
        if (!ch) return ret(c, 0, 0);
    }
}

// ------------------------------------------------------------ numbers
void crt_atoi(rt::Context& c) {
    uint32_t at = arg(c, 0);
    while (crt_type(ld8(c, at)) & kSpace) ++at;
    const uint8_t sign = ld8(c, at);
    if (sign == '-' || sign == '+') ++at;
    // Too large a number wraps, as MSVCR71's does.
    uint32_t v = 0;
    for (uint8_t ch; (ch = ld8(c, at)) >= '0' && ch <= '9'; ++at) v = v * 10 + (ch - '0');
    ret(c, sign == '-' ? 0 - v : v, 0);
}
void crt_wtoi(rt::Context& c) {
    uint32_t at = arg(c, 0);
    for (uint16_t ch; (ch = ld16(c, at)) == ' ' || (ch >= 9 && ch <= 13) || ch == 0xA0;) at += 2;
    const uint16_t sign = ld16(c, at);
    if (sign == '-' || sign == '+') at += 2;
    uint32_t v = 0;
    for (uint16_t ch; (ch = ld16(c, at)) >= '0' && ch <= '9'; at += 2) v = v * 10 + (ch - '0');
    ret(c, sign == '-' ? 0 - v : v, 0);
}
void crt_itoa(rt::Context& c) {
    uint32_t v = arg(c, 0);
    const uint32_t out = arg(c, 1), radix = arg(c, 2);
    if (radix < 2 || radix > 36) stop(c, strf("_itoa to base %u", radix));
    char text[34];
    size_t n = sizeof text;
    const bool minus = radix == 10 && int32_t(v) < 0;
    if (minus) v = 0 - v;
    do text[--n] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % radix];
    while ((v /= radix) != 0);
    if (minus) text[--n] = '-';
    put_text(c, out, {text + n, sizeof text - n});
    ret(c, out, 0);
}
void crt_atof(rt::Context& c) {
    std::string_view text = text_at(c, arg(c, 0));
    while (!text.empty() && (crt_type(uint8_t(text[0])) & kSpace)) text.remove_prefix(1);
    size_t used = 0;
    ret_float(c, parse_double(text, &used), 0);
}

// ------------------------------------------------------------ paths
void crt_splitpath(rt::Context& c) {
    const std::string path(text_at(c, arg(c, 0)));
    std::string_view rest = path, drive;
    if (rest.size() > 1 && rest[1] == ':') drive = rest.substr(0, 2), rest.remove_prefix(2);
    const size_t slash = rest.find_last_of("\\/"), name = slash == std::string_view::npos ? 0 : slash + 1;
    size_t dot = rest.rfind('.');
    if (dot == std::string_view::npos || dot < name) dot = rest.size();
    const std::string_view parts[4] = {drive, rest.substr(0, name), rest.substr(name, dot - name), rest.substr(dot)};
    constexpr size_t kMost[4] = {2, 255, 255, 255};
    for (int i = 0; i < 4; ++i)
        if (const uint32_t out = arg(c, i + 1)) put_text(c, out, parts[i].substr(0, kMost[i]));
    ret(c, c.eax, 0);
}
void crt_makepath(rt::Context& c) {
    std::string part[4];
    for (int i = 0; i < 4; ++i) part[i] = guest_string(c, arg(c, i + 1));
    std::string path;
    if (!part[0].empty()) path = part[0].substr(0, 1) + ":";
    path += part[1];
    if (!part[1].empty() && part[1].back() != '\\' && part[1].back() != '/') path += '\\';
    path += part[2];
    if (!part[3].empty()) path += (part[3][0] == '.' ? "" : ".") + part[3];
    put_text(c, arg(c, 0), path);
    ret(c, c.eax, 0);
}

// ------------------------------------------------------------ each thread's data
std::map<uint32_t, ThreadData>& threads() {
    static std::map<uint32_t, ThreadData> all;
    return all;
}
uint32_t g_block = 0;  // the thread whose data was asked for last, by its block's address
ThreadData* g_data = nullptr;
void forget_thread(rt::Context& c) {
    const auto it = threads().find(c.fs_base);
    if (it == threads().end()) return;
    if (it->second.errno_at) heap_free(it->second.errno_at);
    if (g_block == c.fs_base) g_data = nullptr;
    threads().erase(it);
}
}  // namespace

ThreadData& thread_data(const rt::Context& c) {
    if (c.fs_base == g_block && g_data) return *g_data;
    g_block = c.fs_base;
    g_data = &threads()[c.fs_base];
    return *g_data;
}
uint32_t errno_address(rt::Context& c) {
    ThreadData& t = thread_data(c);
    if (!t.errno_at) {
        t.errno_at = heap_alloc(4);
        if (!t.errno_at) stop(c, "no room for a thread's errno");
        st32(c, t.errno_at, 0);
    }
    return t.errno_at;
}
void set_errno(rt::Context& c, uint32_t value) { st32(c, errno_address(c), value); }

uint16_t crt_type(int32_t ch) {
    if (ch < -1) ch &= 0xFF;  // a signed char passed as it is
    if (ch < 0 || ch > 255) return 0;
    if (ch < 128) {
        const uint16_t type = character_type(uint8_t(ch));
        return ch == 9 && !g_1252 ? uint16_t(type & ~kBlank) : type;
    }
    return g_1252 ? character_type(uint8_t(ch)) : uint16_t(0);
}
uint8_t crt_lower(uint8_t ch) { return g_1252 ? lower_ansi(ch) : ch >= 'A' && ch <= 'Z' ? uint8_t(ch + 32) : ch; }
uint8_t crt_upper(uint8_t ch) { return g_1252 ? upper_ansi(ch) : ch >= 'a' && ch <= 'z' ? uint8_t(ch - 32) : ch; }

double parse_double(std::string_view text, size_t* used) {
    *used = 0;
    size_t i = 0;
    const auto digit = [&](size_t at) { return at < text.size() && text[at] >= '0' && text[at] <= '9'; };
    const bool minus = !text.empty() && text[0] == '-';
    if (!text.empty() && (text[0] == '-' || text[0] == '+')) ++i;
    std::string digits;
    int64_t exponent = 0;
    bool any = false;
    for (; digit(i); ++i) {
        any = true;
        if (!digits.empty() || text[i] != '0') digits += text[i];
    }
    if (i < text.size() && text[i] == '.') {
        ++i;
        for (; digit(i); ++i) {
            any = true;
            --exponent;
            if (!digits.empty() || text[i] != '0') digits += text[i];
        }
    }
    if (!any) return 0.0;
    // Fortran's d is an exponent's letter here too.
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E' || text[i] == 'd' || text[i] == 'D')) {
        size_t at = i + 1;
        const bool down = at < text.size() && text[at] == '-';
        if (at < text.size() && (text[at] == '-' || text[at] == '+')) ++at;
        if (digit(at)) {
            int64_t e = 0;
            for (; digit(at); ++at) e = std::min<int64_t>(e * 10 + (text[at] - '0'), 100000);
            exponent += down ? -e : e;
            i = at;
        }
    }
    *used = i;
    while (!digits.empty() && digits.back() == '0') digits.pop_back(), ++exponent;
    double v = 0;
    constexpr double kTens[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    if (digits.size() <= 15 && exponent >= -22 && exponent <= 22) {
        // Both factors are exact, so the one operation rounds once.
        uint64_t whole = 0;
        for (const char ch : digits) whole = whole * 10 + uint64_t(ch - '0');
        v = exponent < 0 ? double(whole) / kTens[-exponent] : double(whole) * kTens[exponent];
    } else {
        // Without a point in it strtod reads the same in any locale the host may have set.
        v = std::strtod((digits + "e" + std::to_string(exponent)).c_str(), nullptr);
    }
    return minus ? -v : v;
}

void register_crt_text() {
    sched::at_thread_exit(forget_thread);
    static constexpr Import crt[] = {
        {"setlocale", crt_setlocale},
        {"isalpha", is_type<kAlpha>},
        {"isdigit", is_type<kDigit>},
        {"isxdigit", is_type<kHex>},
        {"isspace", is_type<kSpace>},
        {"ispunct", is_type<kPunct>},
        {"isalnum", is_type<kAlpha | kDigit>},
        {"isprint", is_type<kAlpha | kDigit | kPunct | kBlank>},
        {"isupper", is_type<kUpper>},
        {"islower", is_type<kLower>},
        {"iswdigit", crt_iswdigit},
        {"tolower", crt_tolower},
        {"toupper", crt_toupper},
        {"_ismbblead", crt_ismbblead},
        {"_stricmp", crt_stricmp},
        {"_strcmpi", crt_stricmp},
        {"_strnicmp", crt_strnicmp},
        {"strncmp", crt_strncmp},
        {"wcsncmp", crt_wcsncmp},
        {"strchr", crt_strchr},
        {"strrchr", crt_strrchr},
        {"strstr", crt_strstr},
        {"strpbrk", crt_strpbrk},
        {"strlen", crt_strlen},
        {"strtok", crt_strtok},
        {"strncpy", crt_strncpy},
        {"strncat", crt_strncat},
        {"_strnset", crt_strnset},
        {"_strdup", crt_strdup},
        {"_strlwr", crt_strlwr},
        {"_strupr", crt_strupr},
        {"memmove", crt_memmove},
        {"memcpy", crt_memmove},
        {"memset", crt_memset},
        {"wcslen", crt_wcslen},
        {"wcschr", crt_wcschr},
        {"atoi", crt_atoi},
        {"atol", crt_atoi},
        {"_wtoi", crt_wtoi},
        {"_itoa", crt_itoa},
        {"atof", crt_atof},
        {"_splitpath", crt_splitpath},
        {"_makepath", crt_makepath},
    };
    register_imports("msvcr71.dll", crt);
}

}  // namespace qilin::host::win
