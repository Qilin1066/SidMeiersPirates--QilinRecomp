#include "x86_recomp_seh.hpp"

#include "x86_abi.hpp"
#include "x86_call_abi.hpp"

#include <windows.h>

#include <cstring>

namespace pirates::recomp {
namespace {

constexpr auto eax = static_cast<std::size_t>(x86::Reg::eax);
constexpr auto esp = static_cast<std::size_t>(x86::Reg::esp);
constexpr auto ebp = static_cast<std::size_t>(x86::Reg::ebp);
constexpr std::uint32_t word = sizeof(std::uint32_t);
constexpr std::uint32_t raise_frame_bytes = 5 * word;
constexpr x86::CallSignature handler_abi{x86::CallConvention::cdecl_call, 4};
constexpr auto handler_frame_bytes = (1 + handler_abi.argument_words) * word;
constexpr DWORD context_flags = WOW64_CONTEXT_CONTROL | WOW64_CONTEXT_INTEGER;
constexpr unsigned frame_limit = 256;
static_assert(sizeof(EXCEPTION_RECORD32) == 80 && sizeof(WOW64_CONTEXT) == 716);

template<class T>
void write_record(const X86Memory& memory, std::uint32_t address, const T& value) {
    std::memcpy(memory.write(address, sizeof(T)).data(), &value, sizeof(T));
}

} // namespace

SoftwareException::SoftwareException(x86::GuestContext& guest, const X86Memory& memory)
    : registers_(guest.gpr), x87_(guest.x87), sse_(guest.sse), eflags_(guest.eflags),
      call_site_(guest.last_control_pc), head_(guest.seh_head), next_(head_), raise_esp_(guest.gpr[esp]) {
    x86::check_stack(guest, raise_esp_, raise_frame_bytes);
    const auto call = memory.read(raise_esp_, raise_frame_bytes);
    continuation_ = x86_abi::read32(call);
    code_ = x86_abi::read32(call, word);
    noncontinuable_ = (x86_abi::read32(call, 2 * word) & EXCEPTION_NONCONTINUABLE) != 0;
    if (next_ == x86::end_of_seh_chain) {
        return;
    }

    EXCEPTION_RECORD32 record{};
    record.ExceptionCode = code_;
    record.ExceptionFlags = noncontinuable_ ? EXCEPTION_NONCONTINUABLE : 0;
    record.ExceptionAddress = continuation_;
    const auto args = x86_abi::read32(call, 4 * word);
    if (args) {
        record.NumberParameters = x86_abi::read32(call, 3 * word);
        if (record.NumberParameters > EXCEPTION_MAXIMUM_PARAMETERS) {
            throw std::invalid_argument("Too many guest RaiseException arguments");
        }
        if (record.NumberParameters) {
            const auto values = memory.read(args, record.NumberParameters * word);
            std::memcpy(record.ExceptionInformation, values.data(), values.size());
        }
    }
    WOW64_CONTEXT context{};
    context.ContextFlags = context_flags;
    context.Eax = registers_[0];
    context.Ecx = registers_[1];
    context.Edx = registers_[2];
    context.Ebx = registers_[3];
    context.Esp = raise_esp_ + raise_frame_bytes;
    context.Ebp = registers_[ebp];
    context.Esi = registers_[6];
    context.Edi = registers_[7];
    context.Eip = continuation_;
    context.EFlags = eflags_;
    context.SegCs = 0x23;
    context.SegSs = 0x2b;

    constexpr auto scratch_bytes = static_cast<std::uint32_t>(sizeof(context) + sizeof(record));
    if (raise_esp_ < scratch_bytes + handler_frame_bytes + 15) {
        throw x86::GuestMemoryFault(raise_esp_, scratch_bytes + handler_frame_bytes, true);
    }
    record_ = (raise_esp_ - scratch_bytes) & ~15u;
    context_ = record_ + static_cast<std::uint32_t>(sizeof(record));
    const auto start = record_ - static_cast<std::uint32_t>(handler_frame_bytes);
    x86::check_stack(guest, start, raise_esp_ - start, true);
    write_record(memory, record_, record);
    write_record(memory, context_, context);
}

void SoftwareException::restore_registers(x86::GuestContext& guest) const {
    guest.gpr = registers_;
    guest.x87 = x87_;
    guest.sse = sse_;
    guest.eflags = eflags_;
    guest.last_control_pc = call_site_;
    guest.tail_dispatch = {};
    guest.code_write_pending = false;
}

bool SoftwareException::dispatch_next(x86::GuestContext& guest) {
    if (next_ == x86::end_of_seh_chain) {
        return false;
    }
    if (dispatched_ == frame_limit || next_ < raise_esp_ + raise_frame_bytes) {
        throw std::runtime_error("Invalid or excessive guest SEH registration chain");
    }
    const auto frame = x86::read_seh_frame(guest, next_);
    const std::array args{record_, frame.address, context_, 0u};
    restore_registers(guest);
    guest.gpr[esp] = record_;
    x86::enter_abi(guest, frame.handler, handler_return, handler_abi, args);
    next_ = frame.next;
    ++dispatched_;
    if (guest.observe_transfer) {
        guest.observe_transfer(guest.transfer_observer,
                               {x86::ControlTransferKind::call, call_site_, frame.handler,
                                handler_return, guest.gpr[esp]});
    }
    return true;
}

SoftwareException::Disposition SoftwareException::handler_returned(x86::GuestContext& guest, const X86Memory& memory) {
    x86::finish_abi_entry(guest, record_, handler_abi);
    if (guest.seh_head != head_) {
        throw std::runtime_error("Guest SEH handler left a modified registration chain");
    }
    // Raw EXCEPTION_DISPOSITION values, distinct from the filter expression constants.
    const auto disposition = guest.gpr[eax];
    if (disposition == 1) {
        return Disposition::search;
    }
    if (disposition != 0) {
        throw std::runtime_error("Unsupported guest SEH handler disposition");
    }
    if (noncontinuable_) {
        return Disposition::noncontinuable;
    }
    WOW64_CONTEXT context{};
    std::memcpy(&context, memory.read(context_, sizeof(context)).data(), sizeof(context));
    if (context.ContextFlags != context_flags) {
        throw std::runtime_error("Unsupported guest SEH continuation context flags");
    }
    x86::check_stack(guest, context.Esp, 0);
    restore_registers(guest);
    guest.gpr = {context.Eax, context.Ecx, context.Edx, context.Ebx,
                 context.Esp, context.Ebp, context.Esi, context.Edi};
    guest.eip = context.Eip;
    // Restore guest status and direction flags while retaining system/reserved bits.
    constexpr std::uint32_t guest_flags = 0x0cd5;
    guest.eflags = (eflags_ & ~guest_flags) | (context.EFlags & guest_flags);
    return Disposition::resume;
}

} // namespace pirates::recomp
