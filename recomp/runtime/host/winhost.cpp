// The Windows library's shared parts (winhost.hpp): registration, guest text, code page 1252.
#include "winhost.hpp"

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "strf.hpp"

namespace qilin::host::win {
namespace {
Config g_config;

// 0x80 to 0x9F; the rest of 1252 is Latin-1. The five unassigned codes map to themselves, as Windows does.
constexpr std::array<char16_t, 32> kHigh = {0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                            0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                                            0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                            0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};
}  // namespace

void register_all(const Config& configuration) {
    g_config = configuration;
    register_heap();
    register_files();
    register_registry();
    register_kernel();
    register_user();
    register_com();
    register_multimedia();
    register_crt_text();
    register_crt_format();
    register_crt_stdio();
    register_crt_math();
    register_crt_runtime();
}

const Config& config() { return g_config; }

void finish() {
    finish_files();
    finish_registry();
}

void register_imports(const char* module, std::span<const Import> imports) {
    for (const Import& i : imports) register_import(module, i.name, i.fn);
}

void stop(const rt::Context& c, const std::string& why) {
    static std::string said;
    said = why;
    rt::trap(c.esp >= kUserLo && c.esp < kUserHi ? ld32(c, c.esp) : 0, said.c_str());
}

void warn(const char* pattern, ...) {
    va_list args;
    va_start(args, pattern);
    std::fputs("winhost: ", stderr);
    std::vfprintf(stderr, pattern, args);
    va_end(args);
}

uint8_t* range(const rt::Context& c, uint32_t address, uint64_t size) {
    if (size && (address < kUserLo || uint64_t(address) + size > kUserHi))
        stop(c, strf("a Windows function was given %llu bytes at %08X, outside the game's memory",
                     static_cast<unsigned long long>(size), address));
    return c.mem + address;
}

std::string_view text_at(const rt::Context& c, uint32_t address) {
    return {reinterpret_cast<const char*>(range(c, address, 1))};
}

void put_text(rt::Context& c, uint32_t address, std::string_view text) {
    uint8_t* to = range(c, address, text.size() + 1);
    std::memmove(to, text.data(), text.size());
    to[text.size()] = 0;
}

void put64(rt::Context& c, uint32_t address, uint64_t v) {
    st32(c, address, uint32_t(v));
    st32(c, address + 4, uint32_t(v >> 32));
}
uint64_t get64(const rt::Context& c, uint32_t address) {
    return ld32(c, address) | uint64_t(ld32(c, address + 4)) << 32;
}

void fail(rt::Context& c, uint32_t error, uint32_t arg_bytes, uint32_t result) {
    set_last_error(c, error);
    ret(c, result, arg_bytes);
}

char16_t wide_of(uint8_t ansi) { return ansi >= 0x80 && ansi < 0xA0 ? kHigh[ansi - 0x80] : char16_t(ansi); }

std::optional<uint8_t> ansi_of(char16_t wide) {
    if (wide < 0x80 || (wide >= 0xA0 && wide <= 0xFF)) return uint8_t(wide);
    for (size_t i = 0; i < kHigh.size(); ++i)
        if (kHigh[i] == wide) return uint8_t(0x80 + i);
    return std::nullopt;
}

std::string utf8_of_ansi(std::string_view ansi) {
    std::string out;
    out.reserve(ansi.size());
    for (const char a : ansi) {
        const uint32_t w = wide_of(uint8_t(a));
        if (w < 0x80) out += char(w);
        else if (w < 0x800) out += char(0xC0 | w >> 6), out += char(0x80 | (w & 0x3F));
        else out += char(0xE0 | w >> 12), out += char(0x80 | (w >> 6 & 0x3F)), out += char(0x80 | (w & 0x3F));
    }
    return out;
}

namespace {
// A letter and the accent after it as one (code page 1252's). macOS and some of its programs write names that way, and
// so does what was copied or unpacked from there.
std::optional<char> with_accent(char letter, uint32_t accent) {
    static constexpr struct { uint32_t accent; std::string_view letters, whole; } kAccents[] = {
        {0x300, "AEIOUaeiou", "\xC0\xC8\xCC\xD2\xD9\xE0\xE8\xEC\xF2\xF9"},
        {0x301, "AEIOUYaeiouy", "\xC1\xC9\xCD\xD3\xDA\xDD\xE1\xE9\xED\xF3\xFA\xFD"},
        {0x302, "AEIOUaeiou", "\xC2\xCA\xCE\xD4\xDB\xE2\xEA\xEE\xF4\xFB"},
        {0x303, "ANOano", "\xC3\xD1\xD5\xE3\xF1\xF5"},
        {0x308, "AEIOUYaeiouy", "\xC4\xCB\xCF\xD6\xDC\x9F\xE4\xEB\xEF\xF6\xFC\xFF"},
        {0x30A, "Aa", "\xC5\xE5"},
        {0x30C, "SZsz", "\x8A\x8E\x9A\x9E"},
        {0x327, "Cc", "\xC7\xE7"},
    };
    for (const auto& a : kAccents)
        if (const size_t at = a.accent == accent ? a.letters.find(letter) : std::string_view::npos; at != std::string_view::npos)
            return a.whole[at];
    return std::nullopt;
}
}  // namespace

std::string ansi_of_utf8(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t b = uint8_t(s[i++]);
        uint32_t w = b;
        int more = 0;
        if (b >= 0xF0) w = b & 7, more = 3;
        else if (b >= 0xE0) w = b & 15, more = 2;
        else if (b >= 0xC0) w = b & 31, more = 1;
        for (; more && i < s.size() && (uint8_t(s[i]) & 0xC0) == 0x80; --more) w = w << 6 | (uint8_t(s[i++]) & 0x3F);
        if (const auto whole = out.empty() ? std::nullopt : with_accent(out.back(), w)) {
            out.back() = *whole;
            continue;
        }
        const auto a = w < 0x10000 ? ansi_of(char16_t(w)) : std::nullopt;
        out += a ? char(*a) : '?';
    }
    return out;
}

uint8_t lower_ansi(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return uint8_t(c + 32);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return uint8_t(c + 32);
    if (c == 0x8A || c == 0x8C || c == 0x8E) return uint8_t(c + 16);
    return c == 0x9F ? 0xFF : c;
}
uint8_t upper_ansi(uint8_t c) {
    if (c >= 'a' && c <= 'z') return uint8_t(c - 32);
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return uint8_t(c - 32);
    if (c == 0x9A || c == 0x9C || c == 0x9E) return uint8_t(c - 16);
    return c == 0xFF ? 0x9F : c;
}
bool same_name(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (lower_ansi(uint8_t(a[i])) != lower_ansi(uint8_t(b[i]))) return false;
    return true;
}

}  // namespace qilin::host::win
