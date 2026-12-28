#include "x86_code_fallback.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace pirates::recomp {
namespace {

using namespace x86;

struct TruncatedInstruction {};

class Fetch {
public:
    explicit Fetch(std::span<const std::byte> code) : code_(code.first(std::min(code.size(), std::size_t{15}))) {}

    std::uint32_t take(std::size_t width) {
        if (width > code_.size() - offset_) {
            throw TruncatedInstruction{};
        }
        std::uint32_t value{};
        for (std::size_t i = 0; i < width; ++i) {
            value |= std::to_integer<std::uint32_t>(code_[offset_++]) << (8 * i);
        }
        return value;
    }

    [[nodiscard]] std::uint32_t size() const { return static_cast<std::uint32_t>(offset_); }

private:
    std::span<const std::byte> code_;
    std::size_t offset_{};
};

enum class Action {
    unsupported, nop, mov, extend, extend_signed, lea, alu, cmov, setcc,
    push, pop, leave, conditional_branch, jump, jump_to, call, call_to, ret,
};

struct Instruction {
    Action action{};
    Operand dst{};
    Operand src{};
    Alu operation{};
    Condition predicate{};
    std::uint32_t immediate{};
    std::uint8_t width{4};
};

constexpr std::array alu_operations{Alu::Add, Alu::Or, Alu::Adc, Alu::Sbb,
                                    Alu::And, Alu::Sub, Alu::Xor, Alu::Cmp};

constexpr std::array conditions{Condition::O, Condition::No, Condition::B, Condition::Ae,
                                Condition::E, Condition::Ne, Condition::Be, Condition::A,
                                Condition::S, Condition::Ns, Condition::P, Condition::Np,
                                Condition::L, Condition::Ge, Condition::Le, Condition::G};

std::uint32_t sign_extend_byte(std::uint32_t value) {
    return (value ^ 0x80u) - 0x80u;
}

Operand reg(unsigned number, std::uint8_t width) {
    if (width == 1 && number >= 4) {
        return Operand::reg(static_cast<Reg>(number - 4), 1, 8);
    }
    return Operand::reg(static_cast<Reg>(number), width);
}

Operand modrm_operand(Fetch& fetch, std::uint32_t modrm, std::uint8_t width) {
    const auto mode = modrm >> 6;
    const auto rm = modrm & 7u;
    if (mode == 3) {
        return reg(rm, width);
    }

    auto base_field = rm;
    auto index = Reg::none;
    std::uint8_t scale = 1;
    if (rm == 4) {
        const auto sib = fetch.take(1);
        const auto index_field = (sib >> 3) & 7u;
        if (index_field != 4) {
            index = static_cast<Reg>(index_field);
            scale = static_cast<std::uint8_t>(1u << (sib >> 6));
        }
        base_field = sib & 7u;
    }
    const bool absent_base = mode == 0 && base_field == 5;
    const auto base = absent_base ? Reg::none : static_cast<Reg>(base_field);
    const auto displacement = absent_base || mode == 2 ? fetch.take(4)
                            : mode == 1 ? sign_extend_byte(fetch.take(1)) : 0u;
    return Operand::mem(width, base, index, scale, displacement);
}

struct Operands {
    Operand rm;
    Operand encoded_reg;
    unsigned selector;
};

Operands modrm(Fetch& fetch, std::uint8_t operand_width, std::uint8_t register_width) {
    const auto encoded = fetch.take(1);
    const auto selector = (encoded >> 3) & 7u;
    return {modrm_operand(fetch, encoded, operand_width), reg(selector, register_width), selector};
}

Instruction extended(Fetch& fetch, std::uint8_t width) {
    const auto opcode = fetch.take(1);
    if (opcode >= 0x40 && opcode <= 0x4f) {
        const auto operands = modrm(fetch, width, width);
        return {Action::cmov, operands.encoded_reg, operands.rm, {}, conditions[opcode & 15u]};
    }
    if (opcode >= 0x80 && opcode <= 0x8f && width == 4) {
        return {.action = Action::conditional_branch, .predicate = conditions[opcode & 15u], .immediate = fetch.take(4)};
    }
    if (opcode >= 0x90 && opcode <= 0x9f) {
        const auto operands = modrm(fetch, 1, 1);
        return {.action = Action::setcc, .dst = operands.rm, .predicate = conditions[opcode & 15u]};
    }
    switch (opcode) {
    case 0x1f:
        return {.action = modrm(fetch, width, width).selector == 0 ? Action::nop : Action::unsupported};
    case 0xb6: case 0xb7: case 0xbe: case 0xbf: {
        const auto source_width = static_cast<std::uint8_t>(1u + (opcode & 1u));
        const auto operands = modrm(fetch, source_width, width);
        if (source_width >= width) {
            return {};
        }
        return {opcode >= 0xbe ? Action::extend_signed : Action::extend, operands.encoded_reg, operands.rm};
    }
    default: return {};
    }
}

Instruction decode(Fetch& fetch) {
    auto opcode = fetch.take(1);
    const std::uint8_t width = opcode == 0x66 ? 2 : 4;
    if (width == 2) {
        opcode = fetch.take(1);
    }
    const auto byte_or_word = static_cast<std::uint8_t>(opcode & 1u ? width : 1u);

    if (opcode < 0x40 && (opcode & 7u) <= 5) {
        const auto operation = alu_operations[opcode >> 3];
        const auto form = opcode & 7u;
        if (form >= 4) {
            return {Action::alu, reg(0, byte_or_word), Operand::imm(fetch.take(byte_or_word), byte_or_word), operation};
        }
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        return form & 2u ? Instruction{Action::alu, operands.encoded_reg, operands.rm, operation}
                         : Instruction{Action::alu, operands.rm, operands.encoded_reg, operation};
    }
    if (opcode >= 0x40 && opcode <= 0x4f) {
        return {.action = Action::alu, .dst = reg(opcode & 7u, width), .operation = opcode < 0x48 ? Alu::Inc : Alu::Dec};
    }
    if (opcode >= 0x50 && opcode <= 0x5f) {
        const auto argument = reg(opcode & 7u, width);
        return opcode < 0x58 ? Instruction{.action = Action::push, .src = argument}
                             : Instruction{.action = Action::pop, .dst = argument};
    }
    if (opcode >= 0x70 && opcode <= 0x7f) {
        return {.action = Action::conditional_branch, .predicate = conditions[opcode & 15u],
                .immediate = sign_extend_byte(fetch.take(1))};
    }
    if (opcode >= 0xb0 && opcode <= 0xbf) {
        const std::uint8_t immediate_width = opcode < 0xb8 ? 1 : width;
        return {Action::mov, reg(opcode & 7u, immediate_width), Operand::imm(fetch.take(immediate_width), immediate_width)};
    }

    switch (opcode) {
    case 0x0f: return extended(fetch, width);
    case 0x68: case 0x6a:
        return {.action = Action::push, .src = Operand::imm(opcode == 0x68 ? fetch.take(width)
                                             : sign_extend_byte(fetch.take(1)), width)};
    case 0x80: case 0x81: case 0x83: {
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        const auto immediate = opcode == 0x83 ? sign_extend_byte(fetch.take(1)) : fetch.take(byte_or_word);
        return {Action::alu, operands.rm, Operand::imm(immediate, byte_or_word), alu_operations[operands.selector]};
    }
    case 0x84: case 0x85: {
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        return {Action::alu, operands.rm, operands.encoded_reg, Alu::Test};
    }
    case 0x88: case 0x89: case 0x8a: case 0x8b: {
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        return opcode & 2u ? Instruction{Action::mov, operands.encoded_reg, operands.rm}
                           : Instruction{Action::mov, operands.rm, operands.encoded_reg};
    }
    case 0x8d: {
        const auto operands = modrm(fetch, width, width);
        return operands.rm.kind == Operand::Kind::memory ? Instruction{Action::lea, operands.encoded_reg, operands.rm}
                                                         : Instruction{};
    }
    case 0x8f: {
        const auto operands = modrm(fetch, width, width);
        return operands.selector == 0 ? Instruction{.action = Action::pop, .dst = operands.rm} : Instruction{};
    }
    case 0x90: return {.action = Action::nop};
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        const auto memory = Operand::mem(byte_or_word, Reg::none, Reg::none, 1, fetch.take(4));
        const auto accumulator = reg(0, byte_or_word);
        return opcode & 2u ? Instruction{Action::mov, memory, accumulator}
                           : Instruction{Action::mov, accumulator, memory};
    }
    case 0xa8: case 0xa9:
        return {Action::alu, reg(0, byte_or_word), Operand::imm(fetch.take(byte_or_word), byte_or_word), Alu::Test};
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        constexpr std::array shifts{Alu::Rol, Alu::Ror, Alu::Rcl, Alu::Rcr, Alu::Shl, Alu::Shr, Alu::Shl, Alu::Sar};
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        const auto count = opcode <= 0xc1 ? Operand::imm(fetch.take(1), 1)
                         : opcode <= 0xd1 ? Operand::imm(1, 1) : reg(1, 1);
        return {Action::alu, operands.rm, count, shifts[operands.selector]};
    }
    case 0xc2: case 0xc3:
        return {.action = Action::ret, .immediate = opcode == 0xc2 ? fetch.take(2) : 0, .width = width};
    case 0xc6: case 0xc7: {
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        return operands.selector == 0 ? Instruction{Action::mov, operands.rm, Operand::imm(fetch.take(byte_or_word), byte_or_word)}
                                      : Instruction{};
    }
    case 0xc9: return {.action = Action::leave, .width = width};
    case 0xe3: return {.action = Action::conditional_branch, .predicate = Condition::Ecxz,
                       .immediate = sign_extend_byte(fetch.take(1))};
    case 0xe8: case 0xe9:
        return width == 4 ? Instruction{.action = opcode == 0xe8 ? Action::call : Action::jump, .immediate = fetch.take(4)}
                          : Instruction{};
    case 0xeb: return {.action = Action::jump, .immediate = sign_extend_byte(fetch.take(1))};
    case 0xf3:
        return width == 4 && fetch.take(1) == 0x90 ? Instruction{.action = Action::nop} : Instruction{};
    case 0xf6: case 0xf7: {
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        switch (operands.selector) {
        case 0: return {Action::alu, operands.rm, Operand::imm(fetch.take(byte_or_word), byte_or_word), Alu::Test};
        case 2: return {.action = Action::alu, .dst = operands.rm, .operation = Alu::Not};
        case 3: return {.action = Action::alu, .dst = operands.rm, .operation = Alu::Neg};
        default: return {};
        }
    }
    case 0xfe: case 0xff: {
        const auto operands = modrm(fetch, byte_or_word, byte_or_word);
        if (operands.selector < 2) {
            return {.action = Action::alu, .dst = operands.rm, .operation = operands.selector ? Alu::Dec : Alu::Inc};
        }
        if (opcode == 0xff && operands.selector == 6) return {.action = Action::push, .src = operands.rm};
        if (opcode == 0xff && width == 4) {
            if (operands.selector == 2) return {.action = Action::call_to, .src = operands.rm};
            if (operands.selector == 4) return {.action = Action::jump_to, .src = operands.rm};
        }
        return {};
    }
    default: return {};
    }
}

bool execute(GuestContext& ctx, const Instruction& decoded, std::uint32_t length) {
    auto next = ctx.eip + length;
    switch (decoded.action) {
    case Action::unsupported: return false;
    case Action::nop: break;
    case Action::mov: mov(ctx, decoded.dst, decoded.src); break;
    case Action::extend: mov_extend(ctx, decoded.dst, decoded.src, false); break;
    case Action::extend_signed: mov_extend(ctx, decoded.dst, decoded.src, true); break;
    case Action::lea: lea(ctx, decoded.dst, decoded.src); break;
    case Action::alu: alu(ctx, decoded.operation, decoded.dst, decoded.src); break;
    case Action::cmov: conditional_move(ctx, decoded.predicate, decoded.dst, decoded.src); break;
    case Action::setcc: set_condition(ctx, decoded.predicate, decoded.dst); break;
    case Action::push: push(ctx, decoded.src); break;
    case Action::pop: pop(ctx, decoded.dst); break;
    case Action::leave: leave(ctx, decoded.width); break;
    case Action::conditional_branch:
        if (condition(ctx, decoded.predicate)) {
            ctx.last_control_pc = ctx.eip;
            next += decoded.immediate;
        }
        break;
    case Action::jump:
        ctx.last_control_pc = ctx.eip;
        next += decoded.immediate;
        break;
    case Action::jump_to:
        next = read(ctx, decoded.src);
        ctx.last_control_pc = ctx.eip;
        break;
    case Action::call: call(ctx, Operand::imm(next + decoded.immediate), next); return true;
    case Action::call_to: call(ctx, decoded.src, next); return true;
    case Action::ret: ret(ctx, static_cast<std::uint16_t>(decoded.immediate), decoded.width); return true;
    }
    ctx.eip = next;
    return true;
}

} // namespace

bool interpret_modified_code(x86::GuestContext& ctx, std::span<const std::byte> code) {
    try {
        Fetch fetch(code);
        const auto decoded = decode(fetch);
        return execute(ctx, decoded, fetch.size());
    } catch (const TruncatedInstruction&) {
        return false;
    }
}

} // namespace pirates::recomp
