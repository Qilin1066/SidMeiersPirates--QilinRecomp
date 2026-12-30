#include "x86_x87.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace pirates::x86 {
namespace {

constexpr std::uint16_t invalid = 0x0001;
constexpr std::uint16_t denormal = 0x0002;
constexpr std::uint16_t overflow_exception = 0x0008;
constexpr std::uint16_t underflow_exception = 0x0010;
constexpr std::uint16_t inexact = 0x0020;
constexpr std::uint16_t exception_flags = 0x003f;
constexpr std::uint16_t stack_fault = 0x0040;
constexpr std::uint16_t exception_summary = 0x8080;
constexpr std::uint16_t c0 = 0x0100;
constexpr std::uint16_t c1 = 0x0200;
constexpr std::uint16_t c2 = 0x0400;
constexpr std::uint16_t c3 = 0x4000;
constexpr std::uint16_t top_mask = 0x3800;
constexpr std::uint16_t exponent_mask = 0x7fff;
constexpr std::uint16_t sign_bit = 0x8000;
constexpr std::uint16_t bias = 16383;
constexpr std::uint64_t integer_bit = std::uint64_t{1} << 63;
constexpr std::uint64_t quiet_bit = integer_bit >> 1;

enum class Tag : std::uint16_t { valid, zero, special, empty };
enum class Comparison { ordered, ordered_pop, unordered };

struct Extended {
    std::uint64_t significand;
    std::uint16_t sign_exponent;

    [[nodiscard]] std::uint16_t exponent() const noexcept { return sign_exponent & exponent_mask; }
    [[nodiscard]] bool negative() const noexcept { return (sign_exponent & sign_bit) != 0; }
    [[nodiscard]] bool zero() const noexcept { return exponent() == 0 && significand == 0; }
    [[nodiscard]] bool denormalized() const noexcept {
        // A pseudo-denormal's explicit integer bit is set, but x87 still reports the operand exception.
        return exponent() == 0 && significand != 0;
    }
    [[nodiscard]] bool malformed() const noexcept { return exponent() != 0 && !(significand & integer_bit); }
    [[nodiscard]] bool nan() const noexcept { return exponent() == exponent_mask && significand != integer_bit; }
    [[nodiscard]] bool signaling_nan() const noexcept { return nan() && !(significand & quiet_bit); }
};

constexpr Extended indefinite{integer_bit | quiet_bit, exponent_mask | sign_bit};

std::uint16_t effective_exponent(Extended value) noexcept {
    return std::max<std::uint16_t>(1, value.exponent());
}

// The three extra bits carry the guard, round, and sticky information through alignment
// and a possible normalization shift. An addition can carry into the next high bit.
struct AlignedSignificand {
    std::uint64_t low;
    std::uint64_t high;

    explicit AlignedSignificand(std::uint64_t value) noexcept : low(value << 3), high(value >> 61) {}

    void shift_right(unsigned count) noexcept {
        if (!count) return;
        if (count >= 64) {
            if (count >= 68) {
                low = (low | high) != 0;
            } else {
                const auto shift = count - 64;
                const auto upper = high >> shift;
                low = upper | static_cast<std::uint64_t>(low != 0 || (upper << shift) != high);
            }
            high = 0;
            return;
        }
        const auto sticky = (low << (64 - count)) != 0;
        low = (low >> count) | (high << (64 - count)) | static_cast<std::uint64_t>(sticky);
        high >>= count;
    }

    void shift_left() noexcept {
        high = (high << 1) | (low >> 63);
        low <<= 1;
    }

    void add(AlignedSignificand other) noexcept {
        const auto before = low;
        low += other.low;
        high += other.high + static_cast<std::uint64_t>(low < before);
    }

    void subtract(AlignedSignificand other) noexcept {
        high -= other.high + static_cast<std::uint64_t>(low < other.low);
        low -= other.low;
    }

    [[nodiscard]] bool zero() const noexcept { return (low | high) == 0; }
    [[nodiscard]] bool normalized() const noexcept { return high >= 4; }
    [[nodiscard]] std::uint64_t whole() const noexcept { return (high << 61) | (low >> 3); }
};

bool round_away(unsigned mode, bool negative) noexcept {
    return (mode == 1 && negative) || (mode == 2 && !negative);
}

unsigned precision_bits(std::uint16_t control) noexcept {
    constexpr std::array widths{24u, 64u, 53u, 64u};
    return widths[(control >> 8) & 3u];
}

struct MemoryFloat {
    Extended value;
    bool denormalized = false;
    bool signaling = false;
};

unsigned top(const X87State& x87) noexcept { return (x87.status & top_mask) >> 11; }

unsigned slot(const X87State& x87, unsigned index) {
    if (index >= x87.registers.size()) {
        throw std::invalid_argument("Expected an x87 ST(0) through ST(7) register");
    }
    return (top(x87) + index) & 7u;
}

void update_status(X87State& x87, std::uint16_t mask, std::uint16_t bits) noexcept {
    x87.status = static_cast<std::uint16_t>((x87.status & ~mask) | bits);
}

void set_top(X87State& x87, unsigned next) noexcept {
    update_status(x87, top_mask, static_cast<std::uint16_t>((next & 7u) << 11));
}

bool empty(const X87State& x87, unsigned physical) noexcept {
    return ((x87.tag >> (physical * 2)) & 3u) == static_cast<unsigned>(Tag::empty);
}

void set_tag(X87State& x87, unsigned physical, Tag tag) noexcept {
    const auto shift = physical * 2;
    x87.tag = static_cast<std::uint16_t>((x87.tag & ~(3u << shift)) | (static_cast<unsigned>(tag) << shift));
}

Tag classify(Extended value) noexcept {
    if (value.zero()) return Tag::zero;
    if (value.exponent() == 0 || value.exponent() == exponent_mask || value.malformed()) return Tag::special;
    return Tag::valid;
}

Extended decode_extended(std::span<const std::byte, 10> bytes) noexcept {
    std::uint64_t significand = 0;
    for (unsigned index = 0; index < 8; ++index) {
        significand |= std::to_integer<std::uint64_t>(bytes[index]) << (index * 8);
    }
    const auto sign_exponent = std::to_integer<unsigned>(bytes[8]) | (std::to_integer<unsigned>(bytes[9]) << 8);
    return {significand, static_cast<std::uint16_t>(sign_exponent)};
}

Extended from_slot(const X87State& x87, unsigned physical) noexcept {
    return decode_extended(x87.registers[physical]);
}

void to_slot(X87State& x87, unsigned physical, Extended value) noexcept {
    auto& bytes = x87.registers[physical];
    for (unsigned index = 0; index < 8; ++index) {
        bytes[index] = static_cast<std::byte>((value.significand >> (index * 8)) & 0xffu);
    }
    bytes[8] = static_cast<std::byte>(value.sign_exponent & 0xffu);
    bytes[9] = static_cast<std::byte>(value.sign_exponent >> 8);
    set_tag(x87, physical, classify(value));
}

std::uint16_t pending(const X87State& x87) noexcept {
    return static_cast<std::uint16_t>(x87.status & ~x87.control & exception_flags);
}

void wait(const X87State& x87) {
    if (pending(x87)) {
        throw std::runtime_error("Unmasked guest x87 exception");
    }
}

bool record_exception(X87State& x87, std::uint16_t flags) noexcept {
    x87.status |= flags;
    if (pending(x87)) {
        // FNSTSW can observe a pending exception before the next waiting instruction delivers it.
        x87.status |= exception_summary;
        return false;
    }
    return true;
}

void pop_top(X87State& x87) noexcept {
    const auto physical = top(x87);
    set_tag(x87, physical, Tag::empty);
    set_top(x87, physical + 1);
}

void push_value(X87State& x87, std::optional<Extended> value, std::uint16_t source_exception = 0) {
    const auto next = (top(x87) + 7) & 7u;
    const bool overflow = !empty(x87, next);
    update_status(x87, c1, overflow ? c1 : 0);
    if (overflow || !value) {
        if (!record_exception(x87, invalid | stack_fault)) return;
        value = indefinite;
    } else if (source_exception) {
        const bool masked = record_exception(x87, source_exception);
        // FLD still pushes the converted value when a memory denormal raises an unmasked exception.
        if (!masked && source_exception != denormal) return;
    }
    set_top(x87, next);
    to_slot(x87, next, *value);
}

MemoryFloat decode_ieee(std::uint64_t bits, unsigned fraction_width, unsigned exponent_width, int source_bias) {
    const auto max_exponent = (1u << exponent_width) - 1;
    const auto sign = (bits >> (fraction_width + exponent_width)) ? sign_bit : 0;
    const auto exponent = static_cast<unsigned>((bits >> fraction_width) & max_exponent);
    const auto fraction = bits & ((std::uint64_t{1} << fraction_width) - 1);
    const auto significand = integer_bit | (fraction << (63 - fraction_width));
    if (exponent == max_exponent) {
        return {{significand, static_cast<std::uint16_t>(sign | exponent_mask)},
                false, fraction != 0 && !(significand & quiet_bit)};
    }
    if (exponent) {
        const auto translated = static_cast<unsigned>(static_cast<int>(exponent) - source_bias + bias);
        return {{significand, static_cast<std::uint16_t>(sign | translated)}};
    }
    if (!fraction) {
        return {{0, static_cast<std::uint16_t>(sign)}};
    }
    const auto shift = std::countl_zero(fraction);
    const auto translated = static_cast<unsigned>(bias + 1 - source_bias - (shift + static_cast<int>(fraction_width) - 63));
    return {{fraction << shift, static_cast<std::uint16_t>(sign | translated)}, true};
}

MemoryFloat read_float(const GuestContext& ctx, Operand source) {
    if (source.kind != Operand::Kind::memory || source.segment != Segment::flat) {
        throw std::invalid_argument("Expected a flat guest x87 memory operand");
    }
    if (source.bytes == 4) return decode_ieee(read(ctx, source), 23, 8, 127);
    if (source.bytes == 8) return decode_ieee(read_memory_qword(ctx, source), 52, 11, 1023);
    throw std::invalid_argument("Expected a binary32 or binary64 guest x87 operand");
}

std::uint16_t compare_values(Extended left, Extended right) noexcept {
    if (left.zero() && right.zero()) return c3;
    if (left.negative() != right.negative()) return left.negative() ? c0 : 0;
    // Encoded exponent zero shares exponent one's scale. The integer bit distinguishes subnormals.
    const auto left_exponent = effective_exponent(left);
    const auto right_exponent = effective_exponent(right);
    if (left_exponent == right_exponent && left.significand == right.significand) return c3;
    const bool smaller_magnitude = left_exponent != right_exponent ? left_exponent < right_exponent
                                                                 : left.significand < right.significand;
    return smaller_magnitude != left.negative() ? c0 : 0;
}

void compare(X87State& x87, Comparison mode, std::optional<Extended> source, bool source_denormal = false) {
    const auto physical = top(x87);
    const auto first = from_slot(x87, physical);
    const bool incomplete = empty(x87, physical) || !source;
    const bool unordered = incomplete || first.nan() || source->nan() || first.malformed() || source->malformed();
    bool can_pop = true;
    if (unordered) {
        // FUCOM reports quiet NaNs as unordered without an invalid-operation exception.
        const bool invalid_operand = incomplete || mode != Comparison::unordered || first.malformed() ||
                                     source->malformed() || first.signaling_nan() || source->signaling_nan();
        if (invalid_operand) {
            can_pop = record_exception(x87, static_cast<std::uint16_t>(invalid | (incomplete ? stack_fault : 0)));
        }
        update_status(x87, c0 | c1 | c2 | c3, c0 | c2 | c3);
    } else {
        if (source_denormal || first.denormalized() || source->denormalized()) {
            can_pop = record_exception(x87, denormal);
        }
        update_status(x87, c0 | c1 | c2 | c3, compare_values(first, *source));
    }
    // The comparison status is observable even when a pending fault prevents the pop.
    if (mode == Comparison::ordered_pop && can_pop) pop_top(x87);
}

void compare_register(GuestContext& ctx, Comparison mode, unsigned source) {
    wait(ctx.x87);
    auto& x87 = ctx.x87;
    const auto physical = slot(x87, source);
    compare(x87, mode, empty(x87, physical) ? std::nullopt : std::optional{from_slot(x87, physical)});
}

void compare_memory(GuestContext& ctx, Comparison mode, Operand source) {
    wait(ctx.x87);
    const auto input = read_float(ctx, source);
    compare(ctx.x87, mode, input.value, input.denormalized);
}

void add_finite(X87State& x87, unsigned destination, Extended left, Extended right) {
    auto exponent = static_cast<int>(effective_exponent(left));
    auto source_exponent = static_cast<int>(effective_exponent(right));
    if (exponent < source_exponent || (exponent == source_exponent && left.significand < right.significand)) {
        std::swap(left, right);
        std::swap(exponent, source_exponent);
    }
    const auto mode = (x87.control >> 10) & 3u;
    const bool negative = left.negative();
    const bool same_sign = negative == right.negative();
    const auto sign = negative ? sign_bit : 0;
    AlignedSignificand result(left.significand);
    AlignedSignificand source(right.significand);
    source.shift_right(static_cast<unsigned>(exponent - source_exponent));
    if (same_sign) {
        result.add(source);
    } else {
        result.subtract(source);
    }
    if (result.zero()) {
        to_slot(x87, destination, {0, static_cast<std::uint16_t>((same_sign ? negative : mode == 1) ? sign_bit : 0)});
        return;
    }
    if (result.high >= 8) {
        result.shift_right(1);
        ++exponent;
    } else {
        const bool scale_tiny = !(x87.control & underflow_exception);
        while (!result.normalized() && (exponent > 1 || scale_tiny)) {
            result.shift_left();
            --exponent;
        }
    }

    const auto discarded = 64u - precision_bits(x87.control);
    const auto unit = std::uint64_t{1} << discarded;
    const auto half = unit << 2;
    auto significand = result.whole();
    const auto tail = ((significand & (unit - 1)) << 3) | (result.low & 7u);
    significand &= ~(unit - 1);
    auto flags = static_cast<std::uint16_t>(tail ? inexact : 0);
    bool rounded_up = tail && (mode == 0 ? (tail > half || (tail == half && (significand & unit)))
                                        : round_away(mode, negative));
    if (rounded_up) {
        significand += unit;
        if (!significand) {
            significand = integer_bit;
            ++exponent;
        }
    }

    constexpr int range_bias = 24576;
    if (exponent >= exponent_mask) {
        flags |= overflow_exception;
        if (x87.control & overflow_exception) {
            flags |= inexact;
            rounded_up = mode == 0 || round_away(mode, negative);
            exponent = rounded_up ? exponent_mask : exponent_mask - 1;
            significand = rounded_up ? integer_bit : ~(unit - 1);
        } else {
            exponent -= range_bias;
        }
    } else if (exponent < 1) {
        flags |= underflow_exception;
        exponent += range_bias;
    } else if ((significand & integer_bit) == 0) {
        exponent = 0;
        if (tail) flags |= underflow_exception;
    }
    update_status(x87, c1, rounded_up ? c1 : 0);
    if (flags) record_exception(x87, flags);
    to_slot(x87, destination, {significand, static_cast<std::uint16_t>(sign | exponent)});
}

Extended encode_integer(std::uint64_t magnitude, bool negative) noexcept {
    const auto sign = negative ? sign_bit : 0;
    if (!magnitude) return {0, static_cast<std::uint16_t>(sign)};
    const auto shift = std::countl_zero(magnitude);
    return {magnitude << shift, static_cast<std::uint16_t>(sign | (bias + 63 - shift))};
}

} // namespace

void x87_wait(GuestContext& ctx) {
    wait(ctx.x87);
}

void x87_fld1(GuestContext& ctx) {
    wait(ctx.x87);
    push_value(ctx.x87, Extended{integer_bit, bias});
}

void x87_fldz(GuestContext& ctx) {
    wait(ctx.x87);
    push_value(ctx.x87, Extended{0, 0});
}

void x87_fld(GuestContext& ctx, unsigned source) {
    wait(ctx.x87);
    auto& x87 = ctx.x87;
    const auto physical = slot(x87, source);
    push_value(x87, empty(x87, physical) ? std::nullopt : std::optional{from_slot(x87, physical)});
}

void x87_fld(GuestContext& ctx, Operand source) {
    wait(ctx.x87);
    if (source.bytes == 10) {
        push_value(ctx.x87, decode_extended(read_memory_tbyte(ctx, source)));
        return;
    }
    auto input = read_float(ctx, source);
    if (input.signaling) input.value.significand |= quiet_bit;
    push_value(ctx.x87, input.value, input.signaling ? invalid : input.denormalized ? denormal : 0);
}

void x87_fstp(GuestContext& ctx, unsigned destination) {
    wait(ctx.x87);
    auto& x87 = ctx.x87;
    const auto physical = slot(x87, destination);
    const bool missing = empty(x87, top(x87));
    update_status(x87, c1, 0);
    if (missing && !record_exception(x87, invalid | stack_fault)) return;
    to_slot(x87, physical, missing ? indefinite : from_slot(x87, top(x87)));
    pop_top(x87);
}

void x87_fadd(GuestContext& ctx, unsigned destination, unsigned source) {
    wait(ctx.x87);
    auto& x87 = ctx.x87;
    const auto target = slot(x87, destination);
    const auto argument = slot(x87, source);
    update_status(x87, c1, 0);
    const bool missing = empty(x87, target) || empty(x87, argument);
    const auto left = from_slot(x87, target);
    const auto right = from_slot(x87, argument);
    if (missing || left.malformed() || right.malformed()) {
        if (record_exception(x87, static_cast<std::uint16_t>(invalid | (missing ? stack_fault : 0)))) {
            to_slot(x87, target, indefinite);
        }
        return;
    }
    if (left.nan() || right.nan()) {
        if ((left.signaling_nan() || right.signaling_nan()) && !record_exception(x87, invalid)) return;
        const bool pick_left = !right.nan() || (left.nan() &&
            (left.significand > right.significand || (left.significand == right.significand && !left.negative())));
        auto value = pick_left ? left : right;
        value.significand |= quiet_bit;
        to_slot(x87, target, value);
        return;
    }
    if ((left.denormalized() || right.denormalized()) && !record_exception(x87, denormal)) return;
    const bool infinite_left = left.exponent() == exponent_mask;
    const bool infinite_right = right.exponent() == exponent_mask;
    if (infinite_left && infinite_right && left.negative() != right.negative()) {
        if (record_exception(x87, invalid)) to_slot(x87, target, indefinite);
        return;
    }
    if (infinite_left || infinite_right) {
        to_slot(x87, target, infinite_left ? left : right);
        return;
    }
    add_finite(x87, target, left, right);
}

void x87_fcom(GuestContext& ctx, unsigned source) {
    compare_register(ctx, Comparison::ordered, source);
}

void x87_fcom(GuestContext& ctx, Operand source) {
    compare_memory(ctx, Comparison::ordered, source);
}

void x87_fcomp(GuestContext& ctx, unsigned source) {
    compare_register(ctx, Comparison::ordered_pop, source);
}

void x87_fcomp(GuestContext& ctx, Operand source) {
    compare_memory(ctx, Comparison::ordered_pop, source);
}

void x87_fucom(GuestContext& ctx, unsigned source) {
    compare_register(ctx, Comparison::unordered, source);
}

void x87_fnstsw(GuestContext& ctx, Operand destination) {
    if (destination.bytes != 2 || (destination.kind != Operand::Kind::memory &&
        (destination.kind != Operand::Kind::reg || destination.base != Reg::eax || destination.shift != 0))) {
        throw std::invalid_argument("FNSTSW expects AX or a 16-bit memory destination");
    }
    mov(ctx, destination, Operand::imm(ctx.x87.status, 2));
}

void x87_fldcw(GuestContext& ctx, Operand source) {
    wait(ctx.x87);
    if (source.kind != Operand::Kind::memory || source.bytes != 2) {
        throw std::invalid_argument("FLDCW expects a 16-bit memory source");
    }
    auto& x87 = ctx.x87;
    x87.control = static_cast<std::uint16_t>((read(ctx, source) & 0x1f3f) | 0x0040);
    update_status(x87, exception_summary, pending(x87) ? exception_summary : 0);
}

void x87_frndint(GuestContext& ctx) {
    wait(ctx.x87);
    auto& x87 = ctx.x87;
    const auto physical = top(x87);
    update_status(x87, c1, 0);
    if (empty(x87, physical)) {
        if (record_exception(x87, invalid | stack_fault)) to_slot(x87, physical, indefinite);
        return;
    }

    const auto value = from_slot(x87, physical);
    if (value.malformed()) {
        if (record_exception(x87, invalid)) to_slot(x87, physical, indefinite);
        return;
    }
    if (value.exponent() == exponent_mask) {
        if (value.nan() && !(value.significand & quiet_bit) && record_exception(x87, invalid)) {
            to_slot(x87, physical, {value.significand | quiet_bit, value.sign_exponent});
        }
        return;
    }
    if (value.zero() || value.exponent() >= bias + 63) return;
    if (value.denormalized() && !record_exception(x87, denormal)) return;

    const auto fraction_bits = 63 + bias - value.exponent();
    const auto integer = fraction_bits < 64 ? value.significand >> fraction_bits : 0;
    const auto fraction = fraction_bits < 64 ? value.significand & ((std::uint64_t{1} << fraction_bits) - 1)
                                            : value.significand;
    if (!fraction) return;
    bool increment = false;
    switch ((x87.control >> 10) & 3u) {
    case 0:
        if (fraction_bits <= 64) {
            const auto half = std::uint64_t{1} << (fraction_bits - 1);
            increment = fraction > half || (fraction == half && (integer & 1u));
        }
        break;
    case 1: increment = value.negative(); break;
    case 2: increment = !value.negative(); break;
    case 3: break;
    }
    update_status(x87, c1, increment ? c1 : 0);
    record_exception(x87, inexact); // The rounded result is written even if precision is unmasked.
    to_slot(x87, physical, encode_integer(integer + increment, value.negative()));
}

} // namespace pirates::x86
