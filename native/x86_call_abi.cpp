#include "x86_call_abi.hpp"

#include <algorithm>
#include <limits>

namespace pirates::x86 {
namespace {

constexpr auto esp = static_cast<std::size_t>(Reg::esp);
constexpr std::uint32_t word_size = sizeof(std::uint32_t);
constexpr std::array argument_registers{Reg::ecx, Reg::edx};

struct Layout {
    std::uint32_t registers;
    std::uint32_t stack_bytes;
    std::uint16_t callee_bytes;
};

Layout layout(CallSignature signature) {
    std::uint32_t registers = 0;
    switch (signature.convention) {
    case CallConvention::cdecl_call:
    case CallConvention::stdcall_call:
        break;
    case CallConvention::fastcall_call:
        registers = std::min<std::uint32_t>(signature.argument_words,
                                            static_cast<std::uint32_t>(argument_registers.size()));
        break;
    case CallConvention::thiscall_call:
        if (!signature.argument_words) {
            throw std::invalid_argument("Thiscall requires a this argument");
        }
        registers = 1;
        break;
    default:
        throw std::invalid_argument("Unknown x86 calling convention");
    }
    const auto stack_bytes = (signature.argument_words - registers) * word_size;
    const auto callee_bytes = signature.convention == CallConvention::cdecl_call ? 0 : stack_bytes;
    if (callee_bytes > std::numeric_limits<std::uint16_t>::max()) {
        throw std::invalid_argument("Callee cleanup does not fit the x86 RET immediate");
    }
    return {registers, stack_bytes, static_cast<std::uint16_t>(callee_bytes)};
}

} // namespace

std::uint16_t callee_pop_bytes(CallSignature signature) {
    return layout(signature).callee_bytes;
}

void call_abi(GuestContext& ctx, Operand target, std::uint32_t return_va, CallSignature signature) {
    check_stack(ctx, ctx.gpr[esp], layout(signature).stack_bytes);
    call(ctx, target, return_va);
}

void ret_abi(GuestContext& ctx, std::uint16_t encoded_discard, CallSignature signature) {
    if (encoded_discard != callee_pop_bytes(signature)) {
        throw std::invalid_argument("Guest RET cleanup disagrees with its calling convention");
    }
    ret(ctx, encoded_discard);
}

void enter_abi(GuestContext& ctx, std::uint32_t entry_va, std::uint32_t return_va,
               CallSignature signature, std::span<const std::uint32_t> arguments) {
    const auto frame = layout(signature);
    if (arguments.size() != signature.argument_words) {
        throw std::invalid_argument("Guest entry argument count disagrees with its calling convention");
    }
    const auto frame_size = frame.stack_bytes + word_size;
    const auto top = ctx.gpr[esp];
    if (top < frame_size) {
        throw GuestMemoryFault(top, 4, true);
    }
    const auto entry_esp = top - frame_size;
    check_stack(ctx, entry_esp, frame_size, true);
    write_stack(ctx, entry_esp, return_va);
    for (std::uint32_t index = 0; index < frame.registers; ++index) {
        ctx.gpr[static_cast<std::size_t>(argument_registers[index])] = arguments[index];
    }
    for (std::uint32_t index = frame.registers; index < signature.argument_words; ++index) {
        const auto offset = (index - frame.registers + 1) * word_size;
        write_stack(ctx, entry_esp + offset, arguments[index]);
    }
    ctx.gpr[esp] = entry_esp;
    ctx.eip = entry_va;
}

void finish_abi_entry(GuestContext& ctx, std::uint32_t initial_esp, CallSignature signature) {
    const auto frame = layout(signature);
    const auto caller_bytes = frame.stack_bytes - frame.callee_bytes;
    check_stack(ctx, initial_esp, 0);
    if (initial_esp < caller_bytes || ctx.gpr[esp] != initial_esp - caller_bytes) {
        throw std::runtime_error("Guest entry returned with an unbalanced ESP");
    }
    ctx.gpr[esp] = initial_esp;
}

} // namespace pirates::x86
