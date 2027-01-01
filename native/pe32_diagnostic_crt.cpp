#include "pe32_diagnostic_crt.hpp"

#include "guest_heap.hpp"
#include "pe32_diagnostic_input.hpp"
#include "win32_thunks.hpp"
#include "x86_abi.hpp"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using x86_abi::read32;
using x86_abi::write32;
using Args = std::span<const std::uint32_t>;

constexpr std::uint32_t max_text = 64 * 1024;
constexpr std::size_t max_stream = 64 * 1024 * 1024;

std::uint32_t signed_result(std::int32_t value) noexcept { return std::bit_cast<std::uint32_t>(value); }

double read_double(Args args, std::size_t index) {
    return std::bit_cast<double>(std::uint64_t{args[index]} | (std::uint64_t{args[index + 1]} << 32));
}

void write_string(const X86Memory& memory, std::uint32_t address, std::string_view text) {
    const auto output = memory.write(address, text.size() + 1);
    std::memmove(output.data(), text.data(), text.size());
    output.back() = std::byte{};
}

std::uint16_t read_wide(const X86Memory& memory, std::uint32_t address, std::uint32_t index) {
    if (index > max_text) { throw std::runtime_error("Diagnostic wide string exceeds the checked limit"); }
    const auto bytes = memory.read(address + 2 * index, 2);
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(bytes[0]) | (std::to_integer<unsigned>(bytes[1]) << 8));
}

// Reads at most limit characters without touching memory past the terminator.
std::string_view bounded_string(const X86Memory& memory, std::uint32_t address, std::uint32_t limit) {
    std::uint32_t size = 0;
    while (size < limit) {
        if (size == max_text) { throw std::runtime_error("Diagnostic bounded string exceeds the checked limit"); }
        if (memory.read(address + size, 1).front() == std::byte{}) { break; }
        ++size;
    }
    if (!size) { return {}; }
    return {reinterpret_cast<const char*>(memory.read(address, size).data()), size};
}

std::uint32_t parse_wide_decimal(const X86Memory& memory, std::uint32_t address) {
    std::uint32_t index = 0;
    const auto space = [](std::uint16_t value) { return value == ' ' || (value >= '\t' && value <= '\r'); };
    while (space(read_wide(memory, address, index))) { ++index; }
    const bool negative = read_wide(memory, address, index) == '-';
    if (negative || read_wide(memory, address, index) == '+') { ++index; }
    std::uint32_t value = 0;
    for (;; ++index) {
        const auto digit = read_wide(memory, address, index);
        if (digit < '0' || digit > '9') { return negative ? 0u - value : value; }
        value = value * 10u + (digit - std::uint32_t{'0'});
    }
}

std::wstring read_wide_text(const X86Memory& memory, std::uint32_t address, std::uint32_t size) {
    if (size > max_text) { throw std::runtime_error("Diagnostic wide text exceeds the checked limit"); }
    std::wstring text(size, L'\0');
    if (size) { std::memcpy(text.data(), memory.read(address, 2 * std::size_t{size}).data(), 2 * std::size_t{size}); }
    return text;
}

void write_wide_text(const X86Memory& memory, std::uint32_t address, std::wstring_view text) {
    const auto bytes = std::as_bytes(std::span(text));
    if (!bytes.empty()) { std::ranges::copy(bytes, memory.write(address, bytes.size()).begin()); }
}

// The legacy CRT produces 17 significant digits, then rounds halves away from zero.
struct LegacyDigits {
    std::string digits;
    int exponent{};

    explicit LegacyDigits(double magnitude) {
        std::array<char, 32> text{};
        std::snprintf(text.data(), text.size(), "%.16e", magnitude);
        digits = std::string(1, text[0]) + std::string(text.data() + 2, 16);
        exponent = magnitude == 0.0 ? 0 : std::atoi(text.data() + 19);
    }

    // Keeps count significant digits. Nonpositive counts can still round up to one digit.
    void round(int count) {
        if (count >= static_cast<int>(digits.size())) {
            digits.append(static_cast<std::size_t>(count) - digits.size(), '0');
            return;
        }
        const bool up = count >= 0 && digits[static_cast<std::size_t>(count)] >= '5';
        digits.resize(static_cast<std::size_t>(std::max(count, 0)));
        if (!up) { return; }
        auto position = digits.size();
        while (position && digits[position - 1] == '9') { digits[--position] = '0'; }
        if (position) {
            ++digits[position - 1];
        } else {
            digits.insert(digits.begin(), '1');
            ++exponent;
        }
    }
};

std::string legacy_fixed(LegacyDigits value, int precision, bool point) {
    const auto original = value.exponent;
    value.round(original + 1 + precision);
    std::string digits = value.digits;
    const auto whole = value.exponent + 1;
    if (whole <= 0) {
        digits.insert(0, static_cast<std::size_t>(1 - whole), '0');
    }
    const auto integral = static_cast<std::size_t>(std::max(whole, 1));
    digits.resize(integral + static_cast<std::size_t>(precision), '0');
    if (precision || point) { digits.insert(integral, 1, '.'); }
    return digits;
}

std::string legacy_scientific(LegacyDigits value, int precision, bool point, bool uppercase) {
    value.round(precision + 1);
    value.digits.resize(static_cast<std::size_t>(precision) + 1);
    auto text = value.digits;
    if (precision || point) { text.insert(1, 1, '.'); }
    std::array<char, 16> exponent{};
    std::snprintf(exponent.data(), exponent.size(), uppercase ? "E%c%03d" : "e%c%03d",
                  value.exponent < 0 ? '-' : '+', std::abs(value.exponent));
    return text + exponent.data();
}

std::string legacy_general(const LegacyDigits& value, int precision, bool alternate, bool uppercase) {
    precision = std::max(precision, 1);
    auto rounded = value;
    rounded.round(precision);
    const bool scientific = rounded.exponent < -4 || rounded.exponent >= precision;
    auto text = scientific ? legacy_scientific(value, precision - 1, alternate, uppercase) :
                             legacy_fixed(value, precision - 1 - rounded.exponent, alternate);
    if (!alternate) {
        const auto suffix = scientific ? text.find_first_of("eE") : text.size();
        if (text.find('.') < suffix) {
            auto end = suffix;
            while (text[end - 1] == '0') { --end; }
            if (text[end - 1] == '.') { --end; }
            text.erase(end, suffix - end);
        }
    }
    return text;
}

bool is_ascii_space(int value) noexcept { return value == ' ' || (value >= '\t' && value <= '\r'); }

// Text input for sscanf. The end of the string reads as -1.
struct ScanText {
    std::string_view text;
    std::size_t position{};

    int peek() const { return position < text.size() ? static_cast<unsigned char>(text[position]) : -1; }
    void skip_spaces() {
        while (is_ascii_space(peek())) { ++position; }
    }
};

std::optional<std::uint32_t> scan_integer(ScanText& input, std::size_t width, char conversion) {
    const auto limit = input.position + std::min(width, input.text.size() - input.position);
    const auto at = [&] { return input.position < limit ? input.peek() : -1; };
    bool negative = false;
    if (at() == '-' || at() == '+') {
        negative = at() == '-';
        ++input.position;
    }
    unsigned radix = conversion == 'x' || conversion == 'X' ? 16 : conversion == 'o' ? 8 : 10;
    bool any = false;
    if (at() == '0' && (conversion == 'i' || radix == 16)) {
        any = true;
        ++input.position;
        if (at() == 'x' || at() == 'X') {
            ++input.position;
            radix = 16;
            any = false;
        } else if (conversion == 'i') {
            radix = 8;
        }
    }
    std::uint32_t value = 0;
    for (;; ++input.position, any = true) {
        const auto character = at();
        unsigned digit = 36;
        if (character >= '0' && character <= '9') { digit = static_cast<unsigned>(character - '0'); }
        else if (character >= 'a' && character <= 'f') { digit = static_cast<unsigned>(character - 'a' + 10); }
        else if (character >= 'A' && character <= 'F') { digit = static_cast<unsigned>(character - 'A' + 10); }
        if (digit >= radix) { break; }
        value = value * radix + digit;
    }
    return any ? std::optional(negative ? 0u - value : value) : std::nullopt;
}

std::optional<double> scan_double(ScanText& input, std::size_t width) {
    const auto limit = input.position + std::min(width, input.text.size() - input.position);
    const auto at = [&] { return input.position < limit ? input.peek() : -1; };
    const auto digits = [&] {
        const auto begin = input.position;
        while (at() >= '0' && at() <= '9') { ++input.position; }
        return input.position != begin;
    };
    const bool negative = at() == '-';
    if (negative || at() == '+') { ++input.position; }
    const auto begin = input.position;
    bool any = digits();
    if (at() == '.') {
        ++input.position;
        any |= digits();
    }
    if (!any) { return std::nullopt; }
    auto end = input.position;
    if (at() == 'e' || at() == 'E') {
        ++input.position;
        if (at() == '-' || at() == '+') { ++input.position; }
        if (!digits()) { throw std::runtime_error("Diagnostic sscanf requires a complete exponent"); }
        end = input.position;
    }
    double value{};
    const auto text = input.text.substr(begin, end - begin);
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        throw std::runtime_error("Diagnostic sscanf requires a finite decimal value");
    }
    return negative ? -value : value;
}

// The wide printf family reads %s as wide text and %S as narrow text. Only ASCII is checked.
std::uint32_t format_wide(const X86Memory& memory, std::uint32_t output, std::uint32_t format,
                          std::uint32_t arguments) {
    std::string narrow;
    for (std::uint32_t index = 0;; ++index) {
        const auto character = read_wide(memory, format, index);
        if (!character) { break; }
        if (character >= 0x80) { throw std::runtime_error("Diagnostic swprintf requires an ASCII format"); }
        narrow.push_back(static_cast<char>(character));
    }
    for (std::size_t index = 0; index < narrow.size(); ++index) {
        if (narrow[index] != '%') { continue; }
        index = narrow.find_first_not_of("-+ #0123456789.*", index + 1);
        if (index == std::string::npos) { break; }
        const bool sized = narrow[index] == 'h' || narrow[index] == 'l';
        const auto conversion = index + (sized ? 1 : 0);
        if (conversion == narrow.size()) { break; }
        if (sized && std::string_view("sScC").contains(narrow[conversion])) {
            throw std::runtime_error("Diagnostic swprintf does not support sized text conversions");
        }
        if (narrow[conversion] == 'c' || narrow[conversion] == 'C') {
            throw std::runtime_error("Diagnostic swprintf does not support character conversions");
        }
        if (narrow[conversion] == 's') { narrow[conversion] = 'S'; }
        else if (narrow[conversion] == 'S') { narrow[conversion] = 's'; }
        index = conversion;
    }
    const auto text = format_legacy_text(narrow, arguments, memory);
    if (!text || std::ranges::any_of(*text, [](char value) { return static_cast<unsigned char>(value) >= 0x80; })) {
        throw std::runtime_error("Diagnostic swprintf requires a supported format and ASCII text");
    }
    const auto bytes = memory.write(output, 2 * text->size() + 2);
    for (std::size_t index = 0; index <= text->size(); ++index) {
        bytes[2 * index] = static_cast<std::byte>(text->c_str()[index]);
        bytes[2 * index + 1] = std::byte{};
    }
    return static_cast<std::uint32_t>(text->size());
}

} // namespace

std::optional<std::string> format_legacy_text(std::string_view format, std::uint32_t arguments,
                                              const X86Memory& memory) {
    constexpr std::size_t max_field = 512;
    std::string output;
    const auto next_word = [&] {
        const auto value = read32(memory.read(arguments, 4));
        arguments += 4;
        return value;
    };
    for (std::size_t index = 0; index < format.size();) {
        if (format[index] != '%') {
            output.push_back(format[index++]);
            continue;
        }
        if (++index == format.size()) { return std::nullopt; }
        if (format[index] == '%') {
            output.push_back(format[index++]);
            continue;
        }

        bool left = false, plus = false, blank = false, alternate = false, zero = false;
        for (; index < format.size(); ++index) {
            const auto flag = format[index];
            if (flag == '-') { left = true; }
            else if (flag == '+') { plus = true; }
            else if (flag == ' ') { blank = true; }
            else if (flag == '#') { alternate = true; }
            else if (flag == '0') { zero = true; }
            else { break; }
        }
        const auto number = [&]() -> std::int64_t {
            if (index < format.size() && format[index] == '*') {
                ++index;
                return std::bit_cast<std::int32_t>(next_word());
            }
            std::int64_t value = 0;
            while (index < format.size() && format[index] >= '0' && format[index] <= '9') {
                value = std::min<std::int64_t>(value * 10 + (format[index++] - '0'), max_field + 1);
            }
            return value;
        };
        auto width = number();
        if (width < 0) {
            left = true;
            width = -width;
        }
        std::optional<std::int64_t> precision;
        if (index < format.size() && format[index] == '.') {
            ++index;
            precision = number();
            if (*precision < 0) { precision.reset(); }
        }
        bool half = false;
        if (index < format.size() && (format[index] == 'h' || format[index] == 'l')) { half = format[index++] == 'h'; }
        if (index == format.size() || width > std::int64_t{max_field} ||
            precision.value_or(0) > std::int64_t{max_field}) {
            return std::nullopt;
        }

        const auto conversion = format[index++];
        std::string prefix;
        std::string body;
        switch (conversion) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
            auto value = next_word();
            const bool is_signed = conversion == 'd' || conversion == 'i';
            if (half) {
                value = is_signed ? signed_result(static_cast<std::int16_t>(value)) : value & 0xffffu;
            }
            if (is_signed) {
                if (value >> 31) {
                    prefix = "-";
                    value = 0u - value;
                } else if (plus || blank) {
                    prefix = plus ? "+" : " ";
                }
            }
            const int radix = conversion == 'o' ? 8 : conversion == 'x' || conversion == 'X' ? 16 : 10;
            std::array<char, 16> digits{};
            const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value, radix).ptr;
            if (value || precision != std::int64_t{0}) { body.assign(digits.data(), end); }
            if (conversion == 'X') {
                std::ranges::transform(body, body.begin(), [](char digit) {
                    return digit >= 'a' ? static_cast<char>(digit - ('a' - 'A')) : digit;
                });
            }
            if (alternate && radix == 16 && value) { prefix = conversion == 'X' ? "0X" : "0x"; }
            if (precision && body.size() < static_cast<std::size_t>(*precision)) {
                body.insert(0, static_cast<std::size_t>(*precision) - body.size(), '0');
            }
            if (alternate && radix == 8 && !body.starts_with('0')) { body.insert(body.begin(), '0'); }
            zero = zero && !precision;
            break;
        }
        case 'p': {
            std::array<char, 16> digits{};
            std::snprintf(digits.data(), digits.size(), "%08X", next_word());
            body = digits.data();
            break;
        }
        case 'c':
            body.assign(1, static_cast<char>(next_word()));
            break;
        case 's': {
            const auto address = next_word();
            const auto limit = precision ? static_cast<std::uint32_t>(*precision) : UINT32_MAX;
            body = address ? std::string(precision ? bounded_string(memory, address, limit) : memory.string(address)) :
                             std::string("(null)").substr(0, limit);
            break;
        }
        case 'S': {
            const auto address = next_word();
            if (!address) { return std::nullopt; }
            for (std::uint32_t offset = 0; !precision || offset < *precision; ++offset) {
                const auto character = read_wide(memory, address, offset);
                if (!character) { break; }
                if (character >= 0x80) { return std::nullopt; }
                body.push_back(static_cast<char>(character));
            }
            break;
        }
        case 'f': case 'e': case 'E': case 'g': case 'G': {
            const auto low = next_word();
            const auto bits = std::uint64_t{low} | (std::uint64_t{next_word()} << 32);
            const auto value = std::bit_cast<double>(bits);
            if (!std::isfinite(value)) { return std::nullopt; }
            // The legacy CRT drops the sign of a negative zero, but keeps it on values that round to zero.
            if (value < 0.0) {
                prefix = "-";
            } else if (plus || blank) {
                prefix = plus ? "+" : " ";
            }
            const LegacyDigits digits(std::abs(value));
            const auto places = static_cast<int>(precision.value_or(6));
            if (conversion == 'f') {
                body = legacy_fixed(digits, places, alternate);
            } else if (conversion == 'e' || conversion == 'E') {
                body = legacy_scientific(digits, places, alternate, conversion == 'E');
            } else {
                body = legacy_general(digits, places, alternate, conversion == 'G');
            }
            break;
        }
        default:
            return std::nullopt;
        }

        const auto size = prefix.size() + body.size();
        const auto padding = static_cast<std::size_t>(width) > size ? static_cast<std::size_t>(width) - size : 0;
        if (left) {
            output += prefix + body + std::string(padding, ' ');
        } else if (zero) {
            output += prefix + std::string(padding, '0') + body;
        } else {
            output += std::string(padding, ' ') + prefix + body;
        }
    }
    return output;
}

struct DiagnosticCrt::Calls {
    DiagnosticCrt& self;
    X86ThreadState& thread;
    const X86Memory& memory;

    std::uint32_t return_double(double value) const {
        switch (self.cpu_.push_x87_return(value)) {
        case DiagnosticCpu::X87Return::pushed: return thread.eax;
        case DiagnosticCpu::X87Return::stack_full: throw std::runtime_error("The guest x87 stack is full");
        case DiagnosticCpu::X87Return::pending_exception: break;
        }
        throw std::runtime_error("The guest x87 unit has a pending exception");
    }

    // The CRT builds a locale's table from these CT_CTYPE1 flags, which have the values of its own masks.
    static std::uint32_t ansi_type(char byte) {
        CPINFO page{};
        WORD type{};
        if (!GetCPInfo(CP_ACP, &page) || page.MaxCharSize != 1 ||
            !GetStringTypeExA(GetUserDefaultLCID(), CT_CTYPE1, &byte, 1, &type)) {
            throw std::runtime_error("Diagnostic character test requires a single-byte ANSI code page");
        }
        return type & 0x1ffu;
    }

    // The C-locale table also covers ASCII under ANSI code pages.
    std::uint32_t classify(std::uint32_t value, std::uint32_t mask) const {
        constexpr std::uint32_t upper = 1, lower = 2, digit = 4, space = 8, punctuation = 0x10, control = 0x20,
                                blank = 0x40, hex = 0x80;
        if (value == UINT32_MAX) { return 0; }
        if (value >= 0x80) {
            // The CRT table also covers sign-extended bytes. In the C locale both upper halves are empty.
            if (value > UINT8_MAX && value < UINT32_MAX - 127) {
                throw std::runtime_error("Diagnostic character test requires a byte or EOF");
            }
            return self.locale_.c_ctype() ? 0 : ansi_type(static_cast<char>(value)) & mask;
        }
        std::uint32_t flags = 0;
        if (value >= 'A' && value <= 'Z') { flags = upper | (value <= 'F' ? hex : 0); }
        else if (value >= 'a' && value <= 'z') { flags = lower | (value <= 'f' ? hex : 0); }
        else if (value >= '0' && value <= '9') { flags = digit | hex; }
        else if (value == ' ') { flags = space | blank; }
        else if (value >= '\t' && value <= '\r') { flags = space | control; }
        else if (value < ' ' || value == 0x7f) { flags = control; }
        else { flags = punctuation; }
        return flags & mask;
    }
    std::uint32_t isalpha(Args args) { return classify(args[0], 0x103); }
    std::uint32_t isalnum(Args args) { return classify(args[0], 0x107); }
    std::uint32_t isprint(Args args) { return classify(args[0], 0x157); }
    std::uint32_t ispunct(Args args) { return classify(args[0], 0x10); }
    std::uint32_t isxdigit(Args args) { return classify(args[0], 0x80); }
    std::uint32_t toupper(Args args) {
        if (!classify(args[0], 2)) { return args[0]; }
        if (args[0] < 0x80) { return args[0] - ('a' - 'A'); }
        const auto byte = static_cast<char>(args[0]);
        char upper{};
        if (LCMapStringA(GetUserDefaultLCID(), LCMAP_UPPERCASE, &byte, 1, &upper, 1) != 1) { return args[0]; }
        return static_cast<unsigned char>(upper);
    }

    std::uint32_t strcmpi(Args args) {
        return signed_result(self.locale_.compare_case_insensitive(memory.string(args[0]), memory.string(args[1])));
    }
    std::uint32_t strnicmp(Args args) {
        return signed_result(self.locale_.compare_case_insensitive(bounded_string(memory, args[0], args[2]),
                                                                    bounded_string(memory, args[1], args[2])));
    }
    std::uint32_t strncat(Args args) {
        const auto suffix = std::string(bounded_string(memory, args[1], args[2]));
        write_string(memory, args[0] + static_cast<std::uint32_t>(memory.string(args[0]).size()), suffix);
        return args[0];
    }
    std::uint32_t strnset(Args args) {
        const auto size = bounded_string(memory, args[0], args[2]).size();
        if (size) { std::ranges::fill(memory.write(args[0], size), static_cast<std::byte>(args[1])); }
        return args[0];
    }
    std::uint32_t strpbrk(Args args) {
        const auto offset = memory.text(args[0]).find_first_of(memory.text(args[1]));
        return offset == std::string_view::npos ? 0 : args[0] + static_cast<std::uint32_t>(offset);
    }
    std::uint32_t strtok(Args args) {
        auto& next = self.token_positions_[self.threads_.current_guest_thread_id()];
        const auto delimiters = memory.text(args[1]);
        const auto start = args[0] ? args[0] : next;
        if (!start) { return 0; }
        const auto text = memory.text(start);
        const auto first = text.find_first_not_of(delimiters);
        if (first == std::string_view::npos) {
            next = start + static_cast<std::uint32_t>(text.size());
            return 0;
        }
        const auto last = text.find_first_of(delimiters, first);
        if (last == std::string_view::npos) {
            next = start + static_cast<std::uint32_t>(text.size());
        } else {
            next = start + static_cast<std::uint32_t>(last) + 1;
            memory.write(next - 1, 1).front() = std::byte{};
        }
        return start + static_cast<std::uint32_t>(first);
    }
    std::uint32_t strdup(Args args) {
        if (!args[0]) { return 0; }
        const auto text = std::string(memory.text(args[0]));
        const auto copy = self.heap_.allocate(static_cast<std::uint32_t>(text.size()) + 1).address;
        if (copy) { write_string(memory, copy, text); }
        return copy;
    }
    std::uint32_t itoa(Args args) {
        const auto radix = args[2];
        if (radix < 2 || radix > 36) { throw std::runtime_error("Diagnostic _itoa requires a radix from 2 to 36"); }
        std::array<char, 34> digits{};
        const auto end = radix == 10 ?
            std::to_chars(digits.data(), digits.data() + digits.size(), std::bit_cast<std::int32_t>(args[0])).ptr :
            std::to_chars(digits.data(), digits.data() + digits.size(), args[0], static_cast<int>(radix)).ptr;
        write_string(memory, args[1], {digits.data(), end});
        return args[1];
    }
    std::uint32_t splitpath(Args args) {
        const auto path = std::string(memory.string(args[0]));
        std::array<char, _MAX_DRIVE> drive{};
        std::array<char, _MAX_DIR> directory{};
        std::array<char, _MAX_FNAME> name{};
        std::array<char, _MAX_EXT> extension{};
        if (_splitpath_s(path.c_str(), drive.data(), drive.size(), directory.data(), directory.size(),
                         name.data(), name.size(), extension.data(), extension.size())) {
            throw std::runtime_error("Diagnostic _splitpath requires components within the CRT limits");
        }
        const std::array<std::string_view, 4> parts{drive.data(), directory.data(), name.data(), extension.data()};
        for (std::size_t index = 0; index < parts.size(); ++index) {
            if (args[index + 1]) { write_string(memory, args[index + 1], parts[index]); }
        }
        return thread.eax;
    }
    std::uint32_t makepath(Args args) {
        const auto part = [&](std::size_t index) {
            return args[index] ? std::string(memory.string(args[index])) : std::string{};
        };
        std::array<char, _MAX_PATH> path{};
        if (_makepath_s(path.data(), path.size(), part(1).c_str(), part(2).c_str(), part(3).c_str(), part(4).c_str())) {
            throw std::runtime_error("Diagnostic _makepath requires a result within the CRT limit");
        }
        write_string(memory, args[0], path.data());
        return thread.eax;
    }

    std::uint32_t wcslen(Args args) {
        std::uint32_t size = 0;
        while (read_wide(memory, args[0], size)) { ++size; }
        return size;
    }
    std::uint32_t wcschr(Args args) {
        for (std::uint32_t index = 0;; ++index) {
            const auto value = read_wide(memory, args[0], index);
            if (value == static_cast<std::uint16_t>(args[1])) { return args[0] + 2 * index; }
            if (!value) { return 0; }
        }
    }
    std::uint32_t wcsncmp(Args args) {
        for (std::uint32_t index = 0; index < args[2]; ++index) {
            const auto left = read_wide(memory, args[0], index);
            const auto right = read_wide(memory, args[1], index);
            if (left != right || !left) { return signed_result(std::int32_t{left} - right); }
        }
        return 0;
    }
    std::uint32_t wtoi(Args args) { return parse_wide_decimal(memory, args[0]); }

    std::uint32_t iswdigit(Args args) {
        const auto value = static_cast<std::uint16_t>(args[0]);
        if (value >= 0x80 && value != WEOF) { throw std::runtime_error("Diagnostic iswdigit requires an ASCII character"); }
        return value >= '0' && value <= '9' ? 4 : 0;
    }
    std::uint32_t fpclass(Args args) { return static_cast<std::uint32_t>(::_fpclass(read_double(args, 0))); }
    std::uint32_t snprintf(Args args) {
        // The variadic words follow the return address and three fixed arguments.
        const auto text = format_legacy_text(memory.string(args[2]), thread.esp + 16, memory);
        if (!text) { throw std::runtime_error("Diagnostic _snprintf requires a supported format"); }
        const auto copied = std::min<std::size_t>(text->size(), args[1]);
        const auto written = copied + (text->size() < args[1] ? 1 : 0);
        if (written) { std::memcpy(memory.write(args[0], written).data(), text->c_str(), written); }
        return text->size() > args[1] ? UINT32_MAX : static_cast<std::uint32_t>(text->size());
    }
    std::uint32_t floor(Args args) { return return_double(std::floor(read_double(args, 0))); }
    std::uint32_t ceil(Args args) { return return_double(std::ceil(read_double(args, 0))); }
    std::uint32_t ldexp(Args args) {
        const auto value = read_double(args, 0);
        const auto result = std::ldexp(value, std::bit_cast<std::int32_t>(args[2]));
        if (value != 0.0 && std::isfinite(value) && !std::isnormal(result)) {
            throw std::runtime_error("Diagnostic ldexp requires a normal result");
        }
        return return_double(result);
    }
    std::uint32_t modf(Args args) {
        double whole{};
        const auto fraction = std::modf(read_double(args, 0), &whole);
        const auto bits = std::bit_cast<std::uint64_t>(whole);
        const auto output = memory.write(args[2], sizeof(bits));
        std::memcpy(output.data(), &bits, sizeof(bits));
        return return_double(fraction);
    }
    // Compiler helpers take their operands on the x87 stack. Results use the host's binary64 functions.
    std::uint32_t ftol(Args) {
        const auto value = std::bit_cast<std::uint64_t>(self.cpu_.pop_x87_integer());
        self.cpu_.set_guest_edx(static_cast<std::uint32_t>(value >> 32));
        return static_cast<std::uint32_t>(value);
    }
    template <double (*function)(double)>
    std::uint32_t x87_unary(Args) {
        self.cpu_.apply_x87_unary(function);
        return thread.eax;
    }
    std::uint32_t ci_fmod(Args) {
        self.cpu_.apply_x87_binary([](double value, double divisor) { return std::fmod(value, divisor); });
        return thread.eax;
    }
    std::uint32_t finite(Args args) { return std::isfinite(read_double(args, 0)) ? 1 : 0; }
    std::uint32_t isnan(Args args) { return std::isnan(read_double(args, 0)) ? 1 : 0; }

    // Cooperative guest threads change turns only at imports, so these updates are already indivisible.
    std::uint32_t interlocked_increment(Args args) {
        const auto value = memory.write(args[0], 4);
        write32(value, 0, read32(value) + 1);
        return read32(value);
    }
    std::uint32_t interlocked_exchange(Args args) {
        const auto value = memory.write(args[0], 4);
        const auto previous = read32(value);
        write32(value, 0, args[1]);
        return previous;
    }
    std::uint32_t interlocked_compare_exchange(Args args) {
        const auto value = memory.write(args[0], 4);
        const auto previous = read32(value);
        if (previous == args[2]) { write32(value, 0, args[1]); }
        return previous;
    }
    std::uint32_t lstrcmpi(Args args) {
        // Null operands sort first. The word comparison follows the user locale, as in the native call.
        const auto text = [&](std::uint32_t address) {
            return address ? std::string(memory.string(address)) : std::string{};
        };
        if (!args[0] || !args[1]) { return signed_result((args[0] ? 1 : 0) - (args[1] ? 1 : 0)); }
        return signed_result(::lstrcmpiA(text(args[0]).c_str(), text(args[1]).c_str()));
    }
    std::uint32_t set_last_error(Args args) {
        thread.last_error = args[0];
        return thread.eax;
    }
    std::uint32_t compare_file_time(Args args) {
        const auto read = [&](std::uint32_t address) {
            const auto bytes = memory.read(address, 8);
            return (std::uint64_t{read32(bytes, 4)} << 32) | read32(bytes);
        };
        const auto left = read(args[0]);
        const auto right = read(args[1]);
        return signed_result(left < right ? -1 : left > right ? 1 : 0);
    }
    std::uint32_t output_debug_string(Args args) {
        if (args[0]) { self.debug_output_(memory.string(args[0])); }
        return thread.eax;
    }
    // One processor matches the cooperative guest thread scheduler.
    std::uint32_t get_system_info(Args args) {
        constexpr std::uint32_t granularity = 64 * 1024;
        constexpr std::array<std::uint32_t, 9> info{
            PROCESSOR_ARCHITECTURE_INTEL, 4096, granularity, 0x7ffeffff, 1, 1, PROCESSOR_INTEL_PENTIUM, granularity, 6};
        const auto output = memory.write(args[0], sizeof(info));
        for (std::size_t index = 0; index < info.size(); ++index) { write32(output, 4 * index, info[index]); }
        return thread.eax;
    }
    std::uint32_t is_processor_feature_present(Args args) {
        switch (args[0]) {
        case PF_COMPARE_EXCHANGE_DOUBLE: case PF_MMX_INSTRUCTIONS_AVAILABLE: case PF_XMMI_INSTRUCTIONS_AVAILABLE:
        case PF_RDTSC_INSTRUCTION_AVAILABLE: case PF_XMMI64_INSTRUCTIONS_AVAILABLE: return 1;
        default: return 0;
        }
    }
    std::uint32_t virtual_alloc(Args args) {
        const auto type = args[2];
        if (!type || (type & ~std::uint32_t{MEM_RESERVE | MEM_COMMIT}) || args[3] != PAGE_READWRITE ||
            (args[0] && type != MEM_COMMIT)) {
            throw std::runtime_error("Diagnostic VirtualAlloc requires read-write pages at a system-chosen address");
        }
        auto address = args[0];
        if (const auto error = self.cpu_.allocate_pages(address, args[1], (type & MEM_COMMIT) != 0)) {
            thread.last_error = error;
            return 0;
        }
        return address;
    }
    std::uint32_t virtual_free(Args args) {
        if (args[2] != MEM_RELEASE) { throw std::runtime_error("Diagnostic VirtualFree requires MEM_RELEASE"); }
        const auto error = args[1] ? std::uint32_t{ERROR_INVALID_PARAMETER} : self.cpu_.release_pages(args[0]);
        if (error) { thread.last_error = error; }
        return error ? 0 : 1;
    }
    std::uint32_t get_full_path_name(Args args) {
        auto name = std::string(memory.string(args[0]));
        if (name.empty()) {
            thread.last_error = ERROR_INVALID_NAME;
            return 0;
        }
        const auto separator = [](char character) { return character == '\\' || character == '/'; };
        const bool drive = name.size() > 1 && name[1] == ':';
        if (drive ? name.size() < 3 || !separator(name[2]) : name.size() > 1 && separator(name[0]) && separator(name[1])) {
            throw std::runtime_error("Diagnostic GetFullPathNameA supports local absolute and relative paths");
        }
        if (!drive) {
            const auto current = self.threads_.guest_current_directory();
            name.insert(0, separator(name[0]) ? current.substr(0, 2) : current + '\\');
        }
        // An absolute input makes this a lexical operation that never reads host paths.
        std::array<char, MAX_PATH> path{};
        const auto size = ::GetFullPathNameA(name.c_str(), static_cast<DWORD>(path.size()), path.data(), nullptr);
        if (!size || size >= path.size()) { throw std::runtime_error("Diagnostic GetFullPathNameA exceeds MAX_PATH"); }
        const std::string_view text{path.data(), size};
        if (args[1] <= size) { return size + 1; }
        write_string(memory, args[2], text);
        if (args[3]) {
            const auto file = static_cast<std::uint32_t>(text.find_last_of('\\') + 1);
            write32(memory.write(args[3], 4), 0, file < size ? args[2] + file : 0);
        }
        return size;
    }
    // The remaining kernel calls come from the startup code of a CRT linked into a guest DLL.
    std::uint32_t get_environment_strings(Args) {
        const auto copy = self.heap_.allocate(static_cast<std::uint32_t>(2 * self.environment_.size())).address;
        if (copy) {
            write_wide_text(memory, copy, self.environment_);
            self.environment_copies_.insert(copy);
        }
        return copy;
    }
    std::uint32_t free_environment_strings(Args args) {
        if (!self.environment_copies_.erase(args[0])) {
            throw std::runtime_error("Diagnostic FreeEnvironmentStringsW requires a live environment copy");
        }
        return self.heap_.free(args[0]) == GuestHeapStatus::ok ? 1 : 0;
    }
    // A headless process has no console or redirected handles.
    std::uint32_t get_std_handle(Args args) {
        if (args[0] <= STD_INPUT_HANDLE && args[0] >= STD_ERROR_HANDLE) { return 0; }
        thread.last_error = ERROR_INVALID_HANDLE;
        return UINT32_MAX;
    }
    std::uint32_t get_file_type(Args args) {
        if (args[0] && args[0] != UINT32_MAX) {
            throw std::runtime_error("Diagnostic GetFileType supports only absent standard handles");
        }
        thread.last_error = ERROR_INVALID_HANDLE;
        return FILE_TYPE_UNKNOWN;
    }
    std::uint32_t set_handle_count(Args args) { return args[0]; }
    std::uint32_t get_acp(Args) { return ::GetACP(); }
    std::uint32_t get_oemcp(Args) { return ::GetOEMCP(); }
    std::uint32_t get_cp_info(Args args) {
        CPINFO info{};
        static_assert(sizeof(info) == 20);
        if (!::GetCPInfo(args[0], &info)) {
            thread.last_error = ::GetLastError();
            return 0;
        }
        std::memcpy(memory.write(args[1], sizeof(info)).data(), &info, sizeof(info));
        return 1;
    }
    std::uint32_t multi_byte_to_wide_char(Args args) {
        const auto flags = args[1];
        const auto capacity = std::bit_cast<std::int32_t>(args[5]);
        if ((flags & ~std::uint32_t{MB_PRECOMPOSED | MB_ERR_INVALID_CHARS})) {
            throw std::runtime_error("Unsupported diagnostic MultiByteToWideChar flags");
        }
        if (!args[2] || !args[3] || capacity < 0 || (capacity && !args[4])) {
            thread.last_error = ERROR_INVALID_PARAMETER;
            return 0;
        }
        const auto size = args[3] == UINT32_MAX ? static_cast<std::uint32_t>(memory.string(args[2]).size()) + 1
                                                : args[3];
        if (size > max_text) {
            throw std::runtime_error("Diagnostic MultiByteToWideChar input exceeds the checked limit");
        }
        const auto bytes = memory.read(args[2], size);
        std::wstring output(std::min<std::size_t>(static_cast<std::size_t>(capacity), 2 * std::size_t{size}), L'\0');
        const auto count = ::MultiByteToWideChar(args[0], flags, reinterpret_cast<const char*>(bytes.data()),
                                                 static_cast<int>(size), output.data(), static_cast<int>(output.size()));
        if (!count) {
            thread.last_error = ::GetLastError();
            return 0;
        }
        if (capacity) {
            write_wide_text(memory, args[4], std::wstring_view(output).substr(0, static_cast<std::size_t>(count)));
        }
        return static_cast<std::uint32_t>(count);
    }
    std::uint32_t wide_size(std::uint32_t address, std::uint32_t size) const {
        if (size != UINT32_MAX) { return size; }
        for (std::uint32_t index = 0;; ++index) {
            if (!read_wide(memory, address, index)) { return index + 1; }
        }
    }
    std::uint32_t get_string_type(Args args) {
        const auto text = read_wide_text(memory, args[1], wide_size(args[1], args[2]));
        std::vector<WORD> types(text.size());
        if (text.empty() || !::GetStringTypeW(args[0], text.data(), static_cast<int>(text.size()), types.data())) {
            thread.last_error = text.empty() ? ERROR_INVALID_PARAMETER : ::GetLastError();
            return 0;
        }
        const auto bytes = std::as_bytes(std::span(types));
        std::ranges::copy(bytes, memory.write(args[3], bytes.size()).begin());
        return 1;
    }
    std::uint32_t lc_map_string(Args args) {
        if (args[1] != LCMAP_LOWERCASE && args[1] != LCMAP_UPPERCASE) {
            throw std::runtime_error("Diagnostic LCMapStringW supports plain case mapping only");
        }
        const auto text = read_wide_text(memory, args[2], wide_size(args[2], args[3]));
        std::wstring output(std::min<std::size_t>(args[5], 2 * text.size()), L'\0');
        const auto count = text.empty() ? 0 :
            ::LCMapStringW(args[0], args[1], text.data(), static_cast<int>(text.size()),
                           output.empty() ? nullptr : output.data(), static_cast<int>(output.size()));
        if (!count) {
            thread.last_error = text.empty() ? ERROR_INVALID_PARAMETER : ::GetLastError();
            return 0;
        }
        if (!output.empty()) {
            write_wide_text(memory, args[4], std::wstring_view(output).substr(0, static_cast<std::size_t>(count)));
        }
        return static_cast<std::uint32_t>(count);
    }
    std::uint32_t set_error_mode(Args args) { return std::exchange(self.error_mode_, args[0]); }
    // The sandbox has no Windows directory, so these only name one.
    std::uint32_t copy_directory(std::uint32_t address, std::uint32_t capacity, std::string_view path) const {
        const auto size = static_cast<std::uint32_t>(path.size());
        if (capacity <= size) { return size + 1; }
        write_string(memory, address, path);
        return size;
    }
    std::uint32_t get_windows_directory(Args args) { return copy_directory(args[0], args[1], "C:\\WINDOWS"); }
    std::uint32_t get_system_directory(Args args) { return copy_directory(args[0], args[1], "C:\\WINDOWS\\system32"); }

    std::uint32_t show_cursor(Args args) {
        self.cursor_display_count_ += args[0] ? 1 : -1;
        return signed_result(self.cursor_display_count_);
    }
    std::uint32_t translate_message(Args args) {
        const auto record = memory.read(args[0], 28);
        return self.input_.translate({read32(record), read32(record, 4), read32(record, 8),
                                      std::bit_cast<std::int32_t>(read32(record, 12)), read32(record, 16),
                                      std::bit_cast<std::int32_t>(read32(record, 20)),
                                      std::bit_cast<std::int32_t>(read32(record, 24))}) ? 1 : 0;
    }
    std::uint32_t def_window_proc(Args args) {
        // These have no default effect on a window without native decorations or a native counterpart.
        static constexpr std::array no_effect{
            WM_ACTIVATE, WM_ACTIVATEAPP, WM_SETFOCUS, WM_KILLFOCUS, WM_MOVE, WM_SIZE, WM_TIMER, WM_KEYDOWN, WM_KEYUP,
            WM_CHAR, WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, WM_RBUTTONDOWN, WM_RBUTTONUP,
            WM_RBUTTONDBLCLK, WM_MBUTTONDOWN, WM_MBUTTONUP, WM_MBUTTONDBLCLK, WM_MOUSEWHEEL, WM_SYSKEYUP, WM_SYSCHAR};
        const auto message = args[1];
        // Alt+F4 would close the window, and a destroyed window takes no default action.
        if (message == WM_SYSKEYDOWN && args[2] != VK_F4) { return 0; }
        if (message == WM_CLOSE && !self.threads_.owns_live_top_level_window(args[0])) { return 0; }
        if (message >= WM_USER || std::ranges::contains(no_effect, message)) { return 0; }
        throw std::runtime_error(std::format("Unsupported diagnostic DefWindowProcA message 0x{:04x}", message));
    }
    // Used unless --guest-module runs the original DLL.
    // A failed open makes the game log the error and skip the movie.
    std::uint32_t bink_open(Args args) {
        self.debug_output_("Bink video is not implemented, skipped " + std::string(memory.string(args[0])));
        return 0;
    }
    std::uint32_t bink_get_error(Args) {
        constexpr std::string_view message = "Video playback is not available";
        if (!self.bink_error_) {
            self.bink_error_ = self.heap_.allocate(static_cast<std::uint32_t>(message.size()) + 1).address;
            if (self.bink_error_) { write_string(memory, self.bink_error_, message); }
        }
        return self.bink_error_;
    }
    std::uint32_t bink_set_sound_system(Args) { return 0; }
    // Miles mixes without DirectSound here, so both optional interface outputs are null.
    std::uint32_t direct_sound_info(Args args) {
        for (const auto output : {args[1], args[2]}) {
            if (output) { write32(memory.write(output, 4), 0, 0); }
        }
        return thread.eax;
    }
    // A headless run has no physical keyboard. Only the input script presses keys.
    std::uint32_t get_async_key_state(Args args) { return self.input_.async_key_state(args[0]); }
    std::uint32_t get_keyboard_state(Args args) {
        const auto output = memory.write(args[0], 256);
        for (std::size_t key = 0; key < output.size(); ++key) {
            const auto state = self.input_.key_state(static_cast<std::uint8_t>(key));
            output[key] = static_cast<std::byte>((state & 0x8000u ? 0x80u : 0u) | (state & 1u));
        }
        return 1;
    }
    std::uint32_t set_keyboard_state(Args args) {
        const auto input = memory.read(args[0], 256);
        for (std::size_t key = 0; key < input.size(); ++key) {
            const auto state = std::to_integer<std::uint32_t>(input[key]);
            self.input_.key_state(static_cast<std::uint8_t>(key)) = (state & 0x80u ? 0x8000u : 0u) | (state & 1u);
        }
        return 1;
    }
    std::uint32_t vk_key_scan(Args args) { return DiagnosticInput::scan_character(args[0] & 0xffu); }
    std::uint32_t map_virtual_key(Args args) {
        switch (args[1]) {
        case 0: return DiagnosticInput::scan_code(args[0]);
        case 1: return DiagnosticInput::key_from_scan_code(args[0]);
        case 2: return DiagnosticInput::unshifted_character(args[0]);
        default: throw std::runtime_error(std::format("Unsupported diagnostic MapVirtualKeyA type {}", args[1]));
        }
    }
    std::uint32_t wait_message(Args) {
        self.input_.wait_for_message("WaitMessage");
        return 1;
    }
    // No joystick is attached.
    std::uint32_t joy_get_pos_ex(Args args) {
        constexpr std::uint32_t joy_info_size = 52;
        if (args[0] >= 16 || read32(memory.read(args[1], joy_info_size)) != joy_info_size) {
            throw std::runtime_error("Diagnostic joyGetPosEx requires a device below 16 and a 52-byte record");
        }
        return JOYERR_UNPLUGGED;
    }

    std::uint32_t require_window(std::uint32_t window) {
        if (self.threads_.owns_live_top_level_window(window)) { return 1; }
        thread.last_error = ERROR_INVALID_WINDOW_HANDLE;
        return 0;
    }
    // Showing changes no focus or size: every visible window is active from its creation.
    std::uint32_t show_window(Args args) {
        switch (args[1]) {
        case SW_HIDE: case SW_SHOWNORMAL: case SW_SHOWNOACTIVATE: case SW_SHOW: case SW_SHOWNA: case SW_RESTORE: break;
        default: throw std::runtime_error(std::format("Unsupported diagnostic ShowWindow command {}", args[1]));
        }
        const auto previous = self.input_.thunks().exchange_window_visibility(args[0], args[1] != SW_HIDE);
        if (!previous) { thread.last_error = ERROR_INVALID_WINDOW_HANDLE; }
        return previous.value_or(false) ? 1 : 0;
    }
    std::uint32_t is_iconic(Args args) {
        static_cast<void>(require_window(args[0])); // Diagnostic windows are never minimized.
        return 0;
    }
    std::uint32_t set_foreground_window(Args args) { return require_window(args[0]); }
    std::uint32_t move_window(Args args) {
        const auto inside = [](std::uint32_t value) {
            return std::in_range<std::int16_t>(std::bit_cast<std::int32_t>(value));
        };
        if (!std::ranges::all_of(args.subspan(1, 4), inside) || (args[3] | args[4]) >> 31) {
            throw std::runtime_error("Diagnostic MoveWindow requires 16-bit coordinates and a positive size");
        }
        if (!require_window(args[0])) { return 0; }
        // Diagnostic windows have no decorations, so window and client rectangles match.
        auto& windows = self.input_.thunks();
        const auto pack = [](std::uint32_t low, std::uint32_t high) {
            return std::bit_cast<std::int32_t>((low & 0xffffu) | (high << 16));
        };
        const HostWindowMessage moved{WM_MOVE, 0, pack(args[1], args[2])};
        const HostWindowMessage sized{WM_SIZE, SIZE_RESTORED, pack(args[3], args[4])};
        return windows.post_host_window_message(args[0], moved) &&
               windows.post_host_window_message(args[0], sized) ? 1 : 0;
    }
    std::uint32_t find_window(Args) {
        // The sandbox holds no other program's windows.
        if (self.threads_.has_live_window()) {
            throw std::runtime_error("Diagnostic FindWindowA supports only a guest without windows");
        }
        return 0;
    }
    std::uint32_t wsprintf(Args args) {
        constexpr std::size_t limit = 1024;
        const auto format = std::string(memory.string(args[1]));
        // wsprintfA lacks the CRT's floating-point, star and signed-flag forms.
        for (std::size_t index = format.find('%'); index != std::string::npos; index = format.find('%', index + 1)) {
            index = format.find_first_not_of("-#0123456789.", index + 1);
            if (index != std::string::npos && format[index] == 'l') { ++index; }
            if (index >= format.size() || !std::string_view("%diuxXsc").contains(format[index])) {
                throw std::runtime_error("Diagnostic wsprintfA requires a supported format");
            }
        }
        const auto text = format_legacy_text(format, thread.esp + 12, memory);
        if (!text || text->size() >= limit) {
            throw std::runtime_error("Diagnostic wsprintfA requires a supported format");
        }
        write_string(memory, args[0], *text);
        return static_cast<std::uint32_t>(text->size());
    }
    // Identifiers count up, so a run repeats exactly.
    std::uint32_t co_create_guid(Args args) {
        const auto output = memory.write(args[0], 16);
        write32(output, 0, ++self.created_guids_);
        write32(output, 4, 0x40000000u); // Version 4.
        write32(output, 8, 0x00000080u); // RFC 4122 variant.
        write32(output, 12, 0);
        return 0;
    }
    std::uint32_t mmio_string_to_fourcc(Args args) {
        const auto text = bounded_string(memory, args[0], 4);
        std::uint32_t code = 0;
        for (std::uint32_t index = 0; index < 4; ++index) {
            auto character = static_cast<unsigned char>(index < text.size() ? text[index] : ' ');
            if ((args[1] & MMIO_TOUPPER) && character >= 'a' && character <= 'z') { character -= 'a' - 'A'; }
            code |= std::uint32_t{character} << (8 * index);
        }
        return code;
    }

    std::uint32_t sscanf(Args args) {
        ScanText input{memory.string(args[0])};
        const auto format = memory.string(args[1]);
        auto arguments = thread.esp + 12;
        const auto next_output = [&] {
            const auto value = read32(memory.read(arguments, 4));
            arguments += 4;
            return value;
        };
        const auto unsupported = [&] {
            throw std::runtime_error("Diagnostic sscanf does not support the format " + std::string(format));
        };
        std::int32_t assigned = 0;
        bool converted = false;
        const auto finish = [&] { return signed_result(converted || input.peek() != -1 ? assigned : -1); };
        for (std::size_t index = 0; index < format.size();) {
            const auto current = static_cast<unsigned char>(format[index]);
            if (is_ascii_space(current)) {
                input.skip_spaces();
                ++index;
                continue;
            }
            if (current != '%' || (index + 1 < format.size() && format[index + 1] == '%')) {
                if (input.peek() != current) { return finish(); }
                ++input.position;
                index += current == '%' ? 2 : 1;
                continue;
            }
            ++index;
            const bool discard = index < format.size() && format[index] == '*';
            if (discard) { ++index; }
            std::size_t width = 0;
            const auto width_begin = index;
            while (index < format.size() && format[index] >= '0' && format[index] <= '9' && width <= max_text) {
                width = width * 10 + static_cast<std::size_t>(format[index++] - '0');
            }
            if (width > max_text || (index != width_begin && !width)) { unsupported(); }
            const bool sized = index < format.size() && (format[index] == 'h' || format[index] == 'l');
            const auto size = sized ? format[index++] : '\0';
            if (index == format.size()) { unsupported(); }
            const auto conversion = format[index++];
            const auto limit = width ? width : std::size_t{max_text};
            if (conversion == 'n') {
                if (!discard) {
                    write32(memory.write(next_output(), 4), 0, static_cast<std::uint32_t>(input.position));
                }
                continue;
            }
            if (conversion != 'c' && conversion != '[') { input.skip_spaces(); }
            switch (conversion) {
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
                const auto value = scan_integer(input, limit, conversion);
                if (!value) { return finish(); }
                if (!discard) {
                    const auto output = memory.write(next_output(), size == 'h' ? 2 : 4);
                    std::memcpy(output.data(), &*value, output.size());
                }
                break;
            }
            case 'f': case 'e': case 'g': {
                if (size == 'h') { unsupported(); }
                const auto value = scan_double(input, limit);
                if (!value) { return finish(); }
                if (discard) { break; }
                if (size == 'l') {
                    std::memcpy(memory.write(next_output(), 8).data(), &*value, 8);
                } else {
                    const auto single = static_cast<float>(*value);
                    std::memcpy(memory.write(next_output(), 4).data(), &single, 4);
                }
                break;
            }
            case 's': case 'c': case '[': {
                if (size) { unsupported(); }
                std::bitset<256> accepted;
                if (conversion == '[') {
                    const bool inverted = index < format.size() && format[index] == '^';
                    if (inverted) { ++index; }
                    const auto set = index;
                    for (;; ++index) {
                        if (index >= format.size()) { unsupported(); }
                        if (format[index] == ']' && index != set) { break; }
                        const auto first = static_cast<unsigned char>(format[index]);
                        auto last = first;
                        if (index + 2 < format.size() && format[index + 1] == '-' && format[index + 2] != ']') {
                            index += 2;
                            last = static_cast<unsigned char>(format[index]);
                            if (last < first) { unsupported(); }
                        }
                        for (unsigned value = first; value <= last; ++value) { accepted.set(value); }
                    }
                    ++index;
                    if (inverted) { accepted.flip(); }
                } else {
                    accepted.set();
                    for (unsigned value = 0; conversion == 's' && value < 256; ++value) {
                        accepted.set(value, !is_ascii_space(static_cast<int>(value)));
                    }
                }
                const auto wanted = conversion == 'c' ? std::max<std::size_t>(width, 1) : limit;
                const auto begin = input.position;
                while (input.position - begin < wanted && input.peek() != -1 &&
                       accepted.test(static_cast<std::size_t>(input.peek()))) { ++input.position; }
                const auto text = input.text.substr(begin, input.position - begin);
                if (text.empty() || (conversion == 'c' && text.size() < wanted)) { return finish(); }
                if (discard) { break; }
                const auto output = memory.write(next_output(), text.size() + (conversion == 'c' ? 0 : 1));
                std::memcpy(output.data(), text.data(), text.size());
                if (conversion != 'c') { output.back() = std::byte{}; }
                break;
            }
            default: unsupported();
            }
            converted = true;
            if (!discard) { ++assigned; }
        }
        return signed_result(assigned);
    }
    std::uint32_t swprintf(Args args) { return format_wide(memory, args[0], args[1], thread.esp + 12); }
    std::uint32_t vswprintf(Args args) { return format_wide(memory, args[0], args[1], args[2]); }

    // Guest files are read only here, as CreateFileA's are. A writable open fails and is logged.
    std::uint32_t fopen(Args args) {
        constexpr std::uint32_t file_size = 32;
        const auto name = std::string(memory.string(args[0]));
        const auto mode = memory.string(args[1]);
        if (mode != "r" && mode != "rt" && mode != "rb") {
            if (mode.empty() || !std::string_view("rwa").contains(mode[0]) ||
                mode.find_first_not_of("rwabt+") != std::string_view::npos) {
                throw std::runtime_error("Unsupported diagnostic fopen mode " + std::string(mode));
            }
            self.debug_output_("fopen refused to write " + name);
            return 0;
        }
        auto bytes = self.threads_.read_sandbox_file(name, max_stream);
        if (!bytes) { return 0; }
        const bool text = mode != "rb";
        if (text) {
            // Text streams end at Ctrl+Z and read CR LF as LF.
            bytes->erase(std::ranges::find(*bytes, std::byte{0x1a}), bytes->end());
            std::size_t size = 0;
            for (std::size_t index = 0; index < bytes->size(); ++index) {
                if ((*bytes)[index] == std::byte{'\r'} && index + 1 < bytes->size() &&
                    (*bytes)[index + 1] == std::byte{'\n'}) {
                    continue;
                }
                (*bytes)[size++] = (*bytes)[index];
            }
            bytes->resize(size);
        }
        const auto file = self.heap_.allocate(file_size, true).address;
        if (file) { self.streams_[file] = {std::move(*bytes), 0, text, false}; }
        return file;
    }
    Stream& stream(std::uint32_t file, std::string_view caller) {
        const auto found = self.streams_.find(file);
        if (found == self.streams_.end()) {
            throw std::runtime_error(std::format("Diagnostic {} requires a stream that fopen returned", caller));
        }
        return found->second;
    }
    std::uint32_t fclose(Args args) {
        static_cast<void>(stream(args[0], "fclose"));
        self.streams_.erase(args[0]);
        static_cast<void>(self.heap_.free(args[0]));
        return 0;
    }
    std::uint32_t fread(Args args) {
        auto& file = stream(args[3], "fread");
        const auto total = std::uint64_t{args[1]} * args[2];
        if (!total) { return 0; }
        if (total > UINT32_MAX) { throw std::runtime_error("Diagnostic fread exceeds the 32-bit address space"); }
        const auto available = file.bytes.size() - file.position;
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(total, available));
        if (count) { std::memcpy(memory.write(args[0], count).data(), file.bytes.data() + file.position, count); }
        file.position += count;
        file.end = count < total;
        return static_cast<std::uint32_t>(count / args[1]);
    }
    std::uint32_t fwrite(Args args) {
        static_cast<void>(stream(args[3], "fwrite"));
        return 0; // Every open stream is read only.
    }
    std::uint32_t fseek(Args args) {
        auto& file = stream(args[0], "fseek");
        const auto offset = std::int64_t{std::bit_cast<std::int32_t>(args[1])};
        if (args[2] > SEEK_END || (file.text && (offset || args[2] == SEEK_CUR))) {
            throw std::runtime_error("Diagnostic fseek supports binary streams and the ends of text streams");
        }
        const auto size = static_cast<std::int64_t>(file.bytes.size());
        const auto target = offset + (args[2] == SEEK_SET ? 0 : args[2] == SEEK_END ? size :
                                      static_cast<std::int64_t>(file.position));
        if (target < 0) { return UINT32_MAX; }
        if (target > size) { throw std::runtime_error("Diagnostic fseek cannot pass the end of the file"); }
        file.position = static_cast<std::size_t>(target);
        file.end = false;
        return 0;
    }
    std::uint32_t fflush(Args args) {
        if (args[0]) { static_cast<void>(stream(args[0], "fflush")); }
        return 0; // Nothing is buffered for writing.
    }
    std::uint32_t refuse_write(std::uint32_t name, std::string_view caller) {
        const auto path = std::string(memory.string(name));
        self.debug_output_(std::format("{} refused to change {}", caller, path));
        thread.last_error = ERROR_ACCESS_DENIED;
        return 0;
    }
    std::uint32_t copy_file(Args args) {
        static_cast<void>(memory.string(args[0]));
        return refuse_write(args[1], "CopyFileA");
    }
    std::uint32_t delete_file(Args args) { return refuse_write(args[0], "DeleteFileA"); }

    // ExitProcess takes the same frame: a return address and the exit code.
    std::uint32_t exit_now(Args) { return thread.eax; }
    std::uint32_t call_new_handler(Args) { return 0; } // The guest cannot install a new handler here.
    // Appends one function to a module's own atexit table and may move the table.
    std::uint32_t dll_on_exit(Args args) {
        const auto begin_output = memory.write(args[1], 4);
        const auto end_output = memory.write(args[2], 4);
        auto begin = read32(begin_output);
        const auto used = read32(end_output) - begin;
        const auto capacity = self.heap_.allocation_size(begin);
        if (!capacity || used > *capacity || used % 4) {
            throw std::runtime_error("Diagnostic __dllonexit requires a table from the CRT heap");
        }
        if (*capacity - used < 4) {
            const auto grown = self.heap_.reallocate(begin, *capacity + std::max(std::min(*capacity, 2048u), 16u));
            if (grown.status != GuestHeapStatus::ok) { return 0; }
            begin = grown.address;
        }
        write32(memory.write(begin + used, 4), 0, args[0]);
        write32(begin_output, 0, begin);
        write32(end_output, 0, begin + used + 4);
        return args[0];
    }

    struct Entry {
        std::string_view module;
        std::string_view symbol;
        std::size_t arity;
        bool caller_cleanup;
        std::uint32_t (Calls::*call)(Args);
    };
    static constexpr std::string_view crt = "msvcr71.dll";
    static constexpr std::string_view kernel = "kernel32.dll";
    static constexpr std::array entries{
        Entry{crt, "isalpha", 1, true, &Calls::isalpha},
        Entry{crt, "isalnum", 1, true, &Calls::isalnum},
        Entry{crt, "isprint", 1, true, &Calls::isprint},
        Entry{crt, "ispunct", 1, true, &Calls::ispunct},
        Entry{crt, "isxdigit", 1, true, &Calls::isxdigit},
        Entry{crt, "toupper", 1, true, &Calls::toupper},
        Entry{crt, "_strcmpi", 2, true, &Calls::strcmpi},
        Entry{crt, "_strnicmp", 3, true, &Calls::strnicmp},
        Entry{crt, "strncat", 3, true, &Calls::strncat},
        Entry{crt, "_strnset", 3, true, &Calls::strnset},
        Entry{crt, "strpbrk", 2, true, &Calls::strpbrk},
        Entry{crt, "strtok", 2, true, &Calls::strtok},
        Entry{crt, "_strdup", 1, true, &Calls::strdup},
        Entry{crt, "_itoa", 3, true, &Calls::itoa},
        Entry{crt, "_splitpath", 5, true, &Calls::splitpath},
        Entry{crt, "_makepath", 5, true, &Calls::makepath},
        Entry{crt, "wcslen", 1, true, &Calls::wcslen},
        Entry{crt, "wcschr", 2, true, &Calls::wcschr},
        Entry{crt, "wcsncmp", 3, true, &Calls::wcsncmp},
        Entry{crt, "_wtoi", 1, true, &Calls::wtoi},
        Entry{crt, "iswdigit", 1, true, &Calls::iswdigit},
        Entry{crt, "_fpclass", 2, true, &Calls::fpclass},
        Entry{crt, "_snprintf", 3, true, &Calls::snprintf},
        Entry{kernel, "lstrcmpiA", 2, false, &Calls::lstrcmpi},
        Entry{crt, "_ftol", 0, true, &Calls::ftol},
        Entry{crt, "_CIfmod", 0, true, &Calls::ci_fmod},
        Entry{crt, "_CIacos", 0, true, &Calls::x87_unary<[](double value) { return std::acos(value); }>},
        Entry{crt, "_CIasin", 0, true, &Calls::x87_unary<[](double value) { return std::asin(value); }>},
        Entry{crt, "_CIcosh", 0, true, &Calls::x87_unary<[](double value) { return std::cosh(value); }>},
        Entry{crt, "_CIexp", 0, true, &Calls::x87_unary<[](double value) { return std::exp(value); }>},
        Entry{crt, "_CIsinh", 0, true, &Calls::x87_unary<[](double value) { return std::sinh(value); }>},
        Entry{crt, "_CItanh", 0, true, &Calls::x87_unary<[](double value) { return std::tanh(value); }>},
        Entry{crt, "floor", 2, true, &Calls::floor},
        Entry{crt, "ceil", 2, true, &Calls::ceil},
        Entry{crt, "ldexp", 3, true, &Calls::ldexp},
        Entry{crt, "modf", 3, true, &Calls::modf},
        Entry{crt, "_finite", 2, true, &Calls::finite},
        Entry{crt, "_isnan", 2, true, &Calls::isnan},
        Entry{kernel, "InterlockedIncrement", 1, false, &Calls::interlocked_increment},
        Entry{kernel, "InterlockedExchange", 2, false, &Calls::interlocked_exchange},
        Entry{kernel, "InterlockedCompareExchange", 3, false, &Calls::interlocked_compare_exchange},
        Entry{kernel, "SetLastError", 1, false, &Calls::set_last_error},
        Entry{kernel, "CompareFileTime", 2, false, &Calls::compare_file_time},
        Entry{kernel, "OutputDebugStringA", 1, false, &Calls::output_debug_string},
        Entry{kernel, "GetFullPathNameA", 4, false, &Calls::get_full_path_name},
        Entry{kernel, "GetSystemInfo", 1, false, &Calls::get_system_info},
        Entry{kernel, "IsProcessorFeaturePresent", 1, false, &Calls::is_processor_feature_present},
        Entry{kernel, "VirtualAlloc", 4, false, &Calls::virtual_alloc},
        Entry{kernel, "VirtualFree", 3, false, &Calls::virtual_free},
        Entry{kernel, "GetEnvironmentStringsW", 0, false, &Calls::get_environment_strings},
        Entry{kernel, "FreeEnvironmentStringsW", 1, false, &Calls::free_environment_strings},
        Entry{kernel, "GetStdHandle", 1, false, &Calls::get_std_handle},
        Entry{kernel, "GetFileType", 1, false, &Calls::get_file_type},
        Entry{kernel, "SetHandleCount", 1, false, &Calls::set_handle_count},
        Entry{kernel, "GetACP", 0, false, &Calls::get_acp},
        Entry{kernel, "GetOEMCP", 0, false, &Calls::get_oemcp},
        Entry{kernel, "GetCPInfo", 2, false, &Calls::get_cp_info},
        Entry{kernel, "MultiByteToWideChar", 6, false, &Calls::multi_byte_to_wide_char},
        Entry{kernel, "GetStringTypeW", 4, false, &Calls::get_string_type},
        Entry{kernel, "LCMapStringW", 6, false, &Calls::lc_map_string},
        Entry{kernel, "SetErrorMode", 1, false, &Calls::set_error_mode},
        Entry{kernel, "GetWindowsDirectoryA", 2, false, &Calls::get_windows_directory},
        Entry{kernel, "GetSystemDirectoryA", 2, false, &Calls::get_system_directory},
        Entry{"user32.dll", "ShowCursor", 1, false, &Calls::show_cursor},
        Entry{"binkw32.dll", "_BinkOpen@8", 2, false, &Calls::bink_open},
        Entry{"binkw32.dll", "_BinkGetError@0", 0, false, &Calls::bink_get_error},
        Entry{"binkw32.dll", "_BinkSetSoundSystem@8", 2, false, &Calls::bink_set_sound_system},
        Entry{"mss32.dll", "_AIL_get_DirectSound_info@12", 3, false, &Calls::direct_sound_info},
        Entry{"user32.dll", "DefWindowProcA", 4, false, &Calls::def_window_proc},
        Entry{"user32.dll", "TranslateMessage", 1, false, &Calls::translate_message},
        Entry{"user32.dll", "GetAsyncKeyState", 1, false, &Calls::get_async_key_state},
        Entry{"user32.dll", "GetKeyboardState", 1, false, &Calls::get_keyboard_state},
        Entry{"user32.dll", "SetKeyboardState", 1, false, &Calls::set_keyboard_state},
        Entry{"user32.dll", "VkKeyScanA", 1, false, &Calls::vk_key_scan},
        Entry{"user32.dll", "MapVirtualKeyA", 2, false, &Calls::map_virtual_key},
        Entry{"user32.dll", "WaitMessage", 0, false, &Calls::wait_message},
        Entry{"user32.dll", "ShowWindow", 2, false, &Calls::show_window},
        Entry{"user32.dll", "IsIconic", 1, false, &Calls::is_iconic},
        Entry{"user32.dll", "SetForegroundWindow", 1, false, &Calls::set_foreground_window},
        Entry{"user32.dll", "MoveWindow", 6, false, &Calls::move_window},
        Entry{"user32.dll", "FindWindowA", 2, false, &Calls::find_window},
        Entry{"user32.dll", "wsprintfA", 2, true, &Calls::wsprintf},
        Entry{"winmm.dll", "joyGetPosEx", 2, false, &Calls::joy_get_pos_ex},
        Entry{"winmm.dll", "mmioStringToFOURCCA", 2, false, &Calls::mmio_string_to_fourcc},
        Entry{"ole32.dll", "CoCreateGuid", 1, false, &Calls::co_create_guid},
        Entry{kernel, "CopyFileA", 3, false, &Calls::copy_file},
        Entry{kernel, "DeleteFileA", 1, false, &Calls::delete_file},
        Entry{crt, "sscanf", 2, true, &Calls::sscanf},
        Entry{crt, "swprintf", 2, true, &Calls::swprintf},
        Entry{crt, "vswprintf", 3, true, &Calls::vswprintf},
        Entry{crt, "fopen", 2, true, &Calls::fopen},
        Entry{crt, "fclose", 1, true, &Calls::fclose},
        Entry{crt, "fread", 4, true, &Calls::fread},
        Entry{crt, "fwrite", 4, true, &Calls::fwrite},
        Entry{crt, "fseek", 3, true, &Calls::fseek},
        Entry{crt, "fflush", 1, true, &Calls::fflush},
        Entry{crt, "_callnewh", 1, true, &Calls::call_new_handler},
        Entry{crt, "__dllonexit", 3, true, &Calls::dll_on_exit},
        Entry{crt, "_exit", 1, true, &Calls::exit_now},
    };
    static constexpr std::uint32_t base = 0xf1e00000;
    static constexpr std::uint32_t stride = 16;
    static constexpr auto thunks = [] {
        std::array<Pe32ImportThunk, entries.size()> result{};
        for (std::uint32_t index = 0; index < result.size(); ++index) {
            result[index] = {entries[index].module, entries[index].symbol, base + index * stride};
        }
        return result;
    }();
};

DiagnosticCrt::DiagnosticCrt(DiagnosticCpu& cpu, GuestHeap& heap, const Win32Thunks& threads, Locale locale,
                             std::function<void(std::string_view)> debug_output, DiagnosticInput& input)
    : cpu_(cpu), heap_(heap), threads_(threads), locale_(std::move(locale)), debug_output_(std::move(debug_output)),
      input_(input) {}

void DiagnosticCrt::configure_environment(std::span<const std::wstring> entries) {
    environment_.clear();
    for (const auto& entry : entries) { environment_.append(entry).push_back(L'\0'); }
    environment_.append(entries.empty() ? 2 : 1, L'\0');
}

std::span<const Pe32ImportThunk> DiagnosticCrt::imports() noexcept { return Calls::thunks; }

bool DiagnosticCrt::invoke(X86ThreadState& thread, const X86Memory& memory) {
    const auto offset = thread.eip - Calls::base;
    const auto index = offset / Calls::stride;
    if (thread.eip < Calls::base || offset % Calls::stride || index >= Calls::entries.size()) { return false; }
    const auto& entry = Calls::entries[index];
    if (entry.call == &Calls::exit_now) {
        thread.eip = diagnostic_exit_thunk;
        return true;
    }
    Calls calls{*this, thread, memory};
    x86_abi::call_frame(thread, memory, entry.arity, !entry.caller_cleanup,
                        [&](Args args) { return (calls.*entry.call)(args); });
    return true;
}

} // namespace pirates
