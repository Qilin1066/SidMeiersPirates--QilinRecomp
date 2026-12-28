#include "x86_x87.hpp"

#include <bit>

namespace pirates::x86 {
namespace {

constexpr std::uint16_t invalid = 0x0001;
constexpr std::uint16_t denormal = 0x0002;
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
    const auto left_exponent = left.exponent() ? left.exponent() : 1;
    const auto right_exponent = right.exponent() ? right.exponent() : 1;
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
