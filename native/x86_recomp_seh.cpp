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
constexpr std::uint32_t status_unwind = 0xc0000027u;
static_assert(sizeof(EXCEPTION_RECORD32) == 80 && sizeof(WOW64_CONTEXT) == 716);

template<class T>
void write_record(const X86Memory& memory, std::uint32_t address, const T& value) {
    std::memcpy(memory.write(address, sizeof(T)).data(), &value, sizeof(T));
}

} // namespace

ExceptionDispatch::ExceptionDispatch(const x86::GuestContext& guest)
    : registers_(guest.gpr), x87_(guest.x87), sse_(guest.sse), eflags_(guest.eflags),
      last_control_pc_(guest.last_control_pc), dispatch_site_(guest.eip), head_(guest.seh_head),
      next_(head_), interrupted_esp_(guest.gpr[esp]), resume_esp_(interrupted_esp_) {}

ExceptionDispatch::ExceptionDispatch(x86::GuestContext& guest, const X86Memory& memory)
    : ExceptionDispatch(guest) {
    x86::check_stack(guest, interrupted_esp_, raise_frame_bytes);
    const auto call = memory.read(interrupted_esp_, raise_frame_bytes);
    dispatch_site_ = last_control_pc_;
    resume_esp_ += raise_frame_bytes;
    continuation_ = x86_abi::read32(call);
    code_ = x86_abi::read32(call, word);
    noncontinuable_ = (x86_abi::read32(call, 2 * word) & EXCEPTION_NONCONTINUABLE) != 0;
    if (next_ == x86::end_of_seh_chain) {
        return;
    }

    const auto args = x86_abi::read32(call, 4 * word);
    std::span<const std::byte> parameters;
    if (args) {
        const auto count = x86_abi::read32(call, 3 * word);
        if (count > EXCEPTION_MAXIMUM_PARAMETERS) {
            throw std::invalid_argument("Too many guest RaiseException arguments");
        }
        if (count) {
            parameters = memory.read(args, count * word);
        }
    }
    write_frame(guest, memory, parameters);
}

ExceptionDispatch::ExceptionDispatch(x86::GuestContext& guest, const X86Memory& memory,
                                     const x86::GuestIllegalInstruction&)
    : ExceptionDispatch(guest) {
    continuation_ = guest.eip;
    code_ = EXCEPTION_ILLEGAL_INSTRUCTION;
    if (next_ != x86::end_of_seh_chain) {
        write_frame(guest, memory);
    }
}

ExceptionDispatch::ExceptionDispatch(x86::GuestContext& guest, const X86Memory& memory, TargetUnwind)
    : ExceptionDispatch(guest) {
    x86::check_stack(guest, interrupted_esp_, raise_frame_bytes);
    const auto call = memory.read(interrupted_esp_, raise_frame_bytes);
    dispatch_site_ = last_control_pc_;
    resume_esp_ += raise_frame_bytes;
    // On Win32 x86, a targeted unwind resumes at the return address and ignores TargetIp.
    continuation_ = x86_abi::read32(call);
    const auto target = x86_abi::read32(call, word);
    if (!target || target == x86::end_of_seh_chain) {
        throw std::runtime_error("Guest RtlUnwind requires a registered target frame");
    }
    auto cursor = next_;
    for (unsigned visited = 0; ; ++visited) {
        if (cursor == x86::end_of_seh_chain || cursor < resume_esp_ || visited == frame_limit) {
            throw std::runtime_error("Guest RtlUnwind target is outside the active registration chain");
        }
        const auto frame = x86::read_seh_frame(guest, cursor);
        if (cursor == target) {
            break;
        }
        cursor = frame.next;
    }
    unwind_target_ = target;
    code_ = status_unwind;
    registers_[eax] = x86_abi::read32(call, 4 * word);
    write_frame(guest, memory, {}, x86_abi::read32(call, 3 * word));
}

void ExceptionDispatch::write_frame(x86::GuestContext& guest, const X86Memory& memory,
                                    std::span<const std::byte> parameters, std::uint32_t supplied_record) {
    EXCEPTION_RECORD32 record{};
    record.ExceptionCode = code_;
    record.ExceptionFlags = is_unwind() ? EXCEPTION_UNWINDING : noncontinuable_ ? EXCEPTION_NONCONTINUABLE : 0;
    record.ExceptionAddress = continuation_;
    record.NumberParameters = static_cast<DWORD>(parameters.size() / word);
    if (!parameters.empty()) {
        std::memcpy(record.ExceptionInformation, parameters.data(), parameters.size());
    }
    WOW64_CONTEXT context{};
    context.ContextFlags = context_flags;
    context.Eax = registers_[0];
    context.Ecx = registers_[1];
    context.Edx = registers_[2];
    context.Ebx = registers_[3];
    context.Esp = resume_esp_;
    context.Ebp = registers_[ebp];
    context.Esi = registers_[6];
    context.Edi = registers_[7];
    context.Eip = continuation_;
    context.EFlags = eflags_;
    context.SegCs = 0x23;
    context.SegSs = 0x2b;

    constexpr auto scratch_bytes = static_cast<std::uint32_t>(sizeof(context) + sizeof(record));
    if (interrupted_esp_ < scratch_bytes + handler_frame_bytes + 15) {
        throw x86::GuestMemoryFault(interrupted_esp_, scratch_bytes + handler_frame_bytes, true);
    }
    scratch_ = (interrupted_esp_ - scratch_bytes) & ~15u;
    record_ = supplied_record ? supplied_record : scratch_;
    context_ = scratch_ + static_cast<std::uint32_t>(sizeof(record));
    const auto start = scratch_ - static_cast<std::uint32_t>(handler_frame_bytes);
    x86::check_stack(guest, start, interrupted_esp_ - start, true);
    if (supplied_record) {
        if (supplied_record < interrupted_esp_ && start < std::uint64_t{supplied_record} + sizeof(record)) {
            throw std::runtime_error("Guest RtlUnwind exception record overlaps the dispatch stack");
        }
        const auto destination = memory.write(supplied_record, sizeof(record));
        std::memcpy(&record, destination.data(), sizeof(record));
        if (record.NumberParameters > EXCEPTION_MAXIMUM_PARAMETERS) {
            throw std::runtime_error("Invalid guest RtlUnwind exception record parameter count");
        }
        code_ = record.ExceptionCode;
        x86_abi::write32(destination, offsetof(EXCEPTION_RECORD32, ExceptionFlags),
                         record.ExceptionFlags | EXCEPTION_UNWINDING);
    } else {
        write_record(memory, record_, record);
    }
    write_record(memory, context_, context);
}

void ExceptionDispatch::restore_registers(x86::GuestContext& guest) const {
    guest.gpr = registers_;
    guest.x87 = x87_;
    guest.sse = sse_;
    guest.eflags = eflags_;
    guest.last_control_pc = last_control_pc_;
    guest.tail_dispatch = {};
    guest.code_write_pending = false;
}

bool ExceptionDispatch::dispatch_next(x86::GuestContext& guest) {
    if (unwind_target_ && next_ == *unwind_target_) {
        restore_registers(guest);
        guest.gpr[esp] = resume_esp_;
        guest.eip = continuation_;
        return false;
    }
    if (next_ == x86::end_of_seh_chain) {
        if (!thunk_esp()) {
            restore_registers(guest);
            guest.eip = continuation_;
        }
        return false;
    }
    if (dispatched_ == frame_limit || next_ < resume_esp_) {
        throw std::runtime_error("Invalid or excessive guest SEH registration chain");
    }
    const auto frame = x86::read_seh_frame(guest, next_);
    const std::array args{record_, frame.address, context_, 0u};
    restore_registers(guest);
    guest.gpr[esp] = scratch_;
    x86::enter_abi(guest, frame.handler, handler_return, handler_abi, args);
    next_ = frame.next;
    ++dispatched_;
    if (guest.observe_transfer) {
        guest.observe_transfer(guest.transfer_observer,
                               {x86::ControlTransferKind::call, dispatch_site_, frame.handler,
                                handler_return, guest.gpr[esp]});
    }
    return true;
}

ExceptionDispatch::Disposition ExceptionDispatch::handler_returned(x86::GuestContext& guest, const X86Memory& memory) {
    x86::finish_abi_entry(guest, scratch_, handler_abi);
    if (guest.seh_head != head_) {
        throw std::runtime_error("Guest SEH handler left a modified registration chain");
    }
    // Raw EXCEPTION_DISPOSITION values, distinct from the filter expression constants.
    const auto disposition = guest.gpr[eax];
    if (is_unwind()) {
        if (disposition != 1) {
            throw std::runtime_error("Unsupported guest RtlUnwind handler disposition");
        }
        x86::set_seh_head(guest, next_);
        head_ = next_;
        return Disposition::search;
    }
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
