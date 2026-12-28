#pragma once

#include "x86_lift_runtime.hpp"

namespace pirates::x86 {

enum class CallConvention : std::uint8_t { cdecl_call, stdcall_call, fastcall_call, thiscall_call };

struct CallSignature {
    CallConvention convention;
    std::uint16_t argument_words;

    bool operator==(const CallSignature&) const = default;
};

[[nodiscard]] std::uint16_t callee_pop_bytes(CallSignature signature);
void call_abi(GuestContext& ctx, Operand target, std::uint32_t return_va, CallSignature signature);
void ret_abi(GuestContext& ctx, std::uint16_t encoded_discard, CallSignature signature);

// Bridge for host-provided DWORD arguments. On entry ESP denotes the empty guest stack top.
void enter_abi(GuestContext& ctx, std::uint32_t entry_va, std::uint32_t return_va,
               CallSignature signature, std::span<const std::uint32_t> arguments);
void finish_abi_entry(GuestContext& ctx, std::uint32_t initial_esp, CallSignature signature);

} // namespace pirates::x86
