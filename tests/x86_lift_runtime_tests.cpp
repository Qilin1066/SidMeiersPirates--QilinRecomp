#include "x86_call_abi.hpp"
#include "x86_x87.hpp"

#include <array>
#include <cstdio>
#include <stdexcept>

namespace {

using namespace pirates::x86;

constexpr std::uint32_t arithmetic = 0x8d5;
constexpr std::uint32_t cf = 0x001;
constexpr std::uint32_t pf = 0x004;
constexpr std::uint32_t af = 0x010;
constexpr std::uint32_t zf = 0x040;
constexpr std::uint32_t sf = 0x080;
constexpr std::uint32_t of = 0x800;

void require(bool value, const char* message) {
    if (!value) { throw std::runtime_error(message); }
}

void arithmetic_cases() {
    const auto al = Operand::reg(Reg::eax, 1);
    const auto ax = Operand::reg(Reg::eax, 2);
    const auto eax = Operand::reg(Reg::eax, 4);
    const auto imm = [](std::uint32_t value) { return Operand::imm(value); };
    GuestContext ctx{};
    ctx.gpr[0] = 0x3456007f;
    alu(ctx, Alu::Add, al, imm(1));
    require(ctx.gpr[0] == 0x34560080 && (ctx.eflags & arithmetic) == (af | sf | of),
            "ADD byte flags or high-register preservation differ");

    ctx.gpr[0] = 0x34567fff;
    ctx.eflags = cf | 2;
    alu(ctx, Alu::Adc, ax, imm(0));
    require(ctx.gpr[0] == 0x34568000 && (ctx.eflags & arithmetic) == (pf | af | sf | of),
            "ADC word carry-in or flags differ");

    ctx.gpr[0] = 0;
    ctx.eflags = cf | 2;
    alu(ctx, Alu::Sbb, eax, imm(0xffffffffu));
    require(ctx.gpr[0] == 0 && (ctx.eflags & arithmetic) == (cf | pf | af | zf),
            "SBB full-width borrow or flags differ");

    ctx.gpr[0] = 0x7fffffff;
    ctx.eflags = cf | 2;
    alu(ctx, Alu::Inc, eax);
    require(ctx.gpr[0] == 0x80000000u && (ctx.eflags & arithmetic) == (cf | pf | af | sf | of),
            "INC failed to preserve carry or set overflow");
    require(condition(ctx, Condition::B) && condition(ctx, Condition::O) && !condition(ctx, Condition::L),
            "Jcc diverged from the arithmetic flags");

    ctx.eflags = 0x202 | cf | of;
    alu(ctx, Alu::Shr, eax, imm(32));
    require(ctx.gpr[0] == 0x80000000u && ctx.eflags == (0x202 | cf | of),
            "Masked zero-count shift changed guest state");
    alu(ctx, Alu::Shr, eax, imm(1));
    require(ctx.gpr[0] == 0x40000000u && (ctx.eflags & (cf | pf | zf | sf | of)) == (pf | of),
            "SHR sign, carry, parity or overflow differ");

    ctx.gpr[0] = 0xaabbcc80u;
    alu(ctx, Alu::Rol, al, imm(1));
    require(ctx.gpr[0] == 0xaabbcc01u && (ctx.eflags & (cf | of)) == (cf | of),
            "ROL byte overflow or carry differ");
    mov_extend(ctx, eax, Operand::reg(Reg::eax, 1, 8), true);
    require(ctx.gpr[0] == 0xffffffccu, "Sign-extending AH did not use the high-byte register");
}

void stack_cases() {
    constexpr std::uint32_t base = 0x5000;
    std::array<std::byte, 64> storage{};
    GuestContext ctx{};
    ctx.memory = storage;
    ctx.memory_base = base;
    const auto sp = Operand::reg(Reg::esp, 4);
    const auto eax = Operand::reg(Reg::eax, 4);
    const auto top = Operand::mem(4, Reg::esp, Reg::none, 1, 0);
    ctx.gpr[4] = base + 48;
    push(ctx, sp);
    require(ctx.gpr[4] == base + 44 && read(ctx, top) == base + 48, "PUSH ESP did not push the original ESP");
    push(ctx, Operand::imm(0x12345678));
    pop(ctx, top);
    require(ctx.gpr[4] == base + 44 && read(ctx, top) == 0x12345678, "POP [ESP] did not address the post-pop stack");

    call(ctx, Operand::imm(0x401000), 0x400123);
    require(ctx.eip == 0x401000 && ctx.gpr[4] == base + 40 && read(ctx, top) == 0x400123,
            "CALL did not push its guest return address");
    ret(ctx, 4);
    require(ctx.eip == 0x400123 && ctx.gpr[4] == base + 48, "RET immediate did not restore guest EIP/ESP");
    lea(ctx, eax, Operand::mem(4, Reg::esp, Reg::none, 1, 0x2000));
    require(ctx.gpr[0] == base + 48 + 0x2000, "LEA dereferenced its address");

    ctx.gpr[4] = base + 60;
    mov(ctx, top, Operand::imm(0xaabbccdd));
    try {
        pop(ctx, top);
    } catch (const std::exception&) {
        require(ctx.gpr[4] == base + 60, "Faulting POP partially committed ESP");
        pop(ctx, sp);
        require(ctx.gpr[4] == 0xaabbccdd, "POP ESP did not replace the adjusted stack pointer");
        return;
    }
    throw std::runtime_error("Out-of-bounds POP destination did not fault");
}

template<class Fault = GuestMemoryFault>
void expect_fault(const auto& action, const char* message) {
    try {
        action();
    } catch (const Fault&) {
        return;
    }
    throw std::runtime_error(message);
}

void expect_memory_fault(const auto& action, std::uint32_t address, std::size_t bytes, bool writing,
                         const char* message) {
    try {
        action();
    } catch (const GuestMemoryFault& fault) {
        require(fault.address == address && fault.bytes == bytes && fault.writing == writing, message);
        return;
    }
    throw std::runtime_error(message);
}

void control_transfer_cases() {
    struct Recording {
        std::array<ControlTransfer, 4> events{};
        std::size_t size{};
    } recording;
    constexpr auto esp = static_cast<std::size_t>(Reg::esp);
    constexpr std::uint32_t bottom = 0x1000;
    constexpr std::uint32_t top = bottom + 32;
    constexpr CallSignature signature{CallConvention::cdecl_call, 0};
    std::array<std::byte, top - bottom> memory{};
    GuestContext guest{};
    guest.memory = memory;
    guest.memory_base = bottom;
    configure_stack(guest, bottom, top);
    guest.gpr[esp] = top;
    guest.eip = 0x401000;
    guest.transfer_observer = &recording;
    guest.observe_transfer = [](void* observer, const ControlTransfer& event) {
        auto& trace = *static_cast<Recording*>(observer);
        trace.events.at(trace.size++) = event;
    };

    call_abi(guest, Operand::imm(0x402000), 0x401005, signature);
    guest.eip = 0x40200A;
    call(guest, Operand::imm(0x402000), 0x40200F);
    guest.eip = 0x402030;
    ret(guest);
    ret_abi(guest, 0, signature);
    require(recording.size == 4 && guest.eip == 0x401005 && guest.gpr[esp] == top,
            "CALL/RET observation changed recursive guest execution");
    const auto& [outer_call, inner_call, inner_return, outer_return] = recording.events;
    require(outer_call.kind == ControlTransferKind::call && outer_call.instruction == 0x401000 &&
            inner_call.kind == ControlTransferKind::call && inner_call.instruction == 0x40200A &&
            inner_call.target == 0x402000 && outer_call.target == inner_call.target &&
            outer_call.return_address == 0x401005 && inner_call.return_address == 0x40200F &&
            outer_call.frame_esp == top - 4 && inner_call.frame_esp == top - 8,
            "CALL events lost a call site, saved return address or stack position");
    require(inner_return.kind == ControlTransferKind::return_ && inner_return.instruction == 0x402030 &&
            outer_return.kind == ControlTransferKind::return_ && outer_return.instruction == 0x40200F &&
            inner_return.target == inner_call.return_address && outer_return.target == outer_call.return_address &&
            inner_return.frame_esp == inner_call.frame_esp && outer_return.frame_esp == outer_call.frame_esp,
            "RET events did not identify the recursive frames they consumed");
    expect_fault([&] { ret(guest); }, "RET from an empty stack did not fault");
    guest.gpr[esp] = bottom;
    expect_fault([&] { call(guest, Operand::imm(0x402000), 0x401005); }, "CALL beyond the stack limit did not fault");
    require(recording.size == 4, "A faulting CALL/RET was recorded as a successful transfer");
}

void frame_cases() {
    constexpr std::uint32_t base = 0x10000;
    constexpr std::uint32_t bottom = base + 0x1000;
    constexpr std::uint32_t top = base + 0x4000;
    constexpr auto esp = static_cast<std::size_t>(Reg::esp);
    std::array<std::byte, top - base> memory{};
    GuestContext ctx{};
    ctx.memory = memory;
    ctx.memory_base = base;
    configure_stack(ctx, bottom, top);

    ctx.gpr[esp] = top - 1;
    ctx.eflags = cf | 2;
    write_stack(ctx, bottom + 1, 0x4321fedcu);
    require(read_stack(ctx, bottom + 1) == 0x4321fedcu && memory[bottom - base + 1] == std::byte{0xdc},
            "Unaligned guest frame accesses are not little endian");
    const auto before_probe = memory;
    probe_stack(ctx, 0x2105);
    require(ctx.gpr[esp] == top - 1 && memory == before_probe, "Probe changed ESP or guest frame contents");
    const auto allocated = allocate_stack(ctx, 0x2105, 16);
    require(allocated == ((top - 1 - 0x2105) & ~15u) && ctx.gpr[esp] == allocated &&
            ctx.eflags == (cf | 2) && memory == before_probe, "Aligned stack allocation changed frame contents or flags");
    expect_fault([&] { allocate_stack(ctx, allocated - bottom + 1); }, "Stack allocation crossed into the image");
    expect_fault<std::invalid_argument>([&] { allocate_stack(ctx, 1, 3); }, "Invalid alignment was accepted");
    expect_fault<std::invalid_argument>([&] { probe_stack(ctx, 1, 0); }, "Invalid probe page size was accepted");
    require(ctx.gpr[esp] == allocated && memory == before_probe, "Failed allocation partially committed state");

    ctx.gpr[esp] = bottom + 2;
    ctx.eip = 0x400100;
    expect_fault([&] { call(ctx, Operand::imm(0x400200), 0x400105); }, "CALL was allowed to leave the stack range");
    require(ctx.eip == 0x400100 && ctx.gpr[esp] == bottom + 2, "Faulting CALL changed EIP or ESP");
    ctx.gpr[esp] = top - 4;
    write_stack(ctx, top - 4, 0x400105);
    expect_fault([&] { ret(ctx, 4); }, "RET cleanup advanced ESP beyond the stack range");
    require(ctx.eip == 0x400100 && ctx.gpr[esp] == top - 4, "Faulting RET changed EIP or ESP");
    ret(ctx);
    require(ctx.eip == 0x400105 && ctx.gpr[esp] == top, "Ordinary RET did not restore the empty stack cursor");

    const auto sp = Operand::reg(Reg::esp, 4);
    ctx.gpr[esp] = bottom + 2;
    expect_fault([&] { mov(ctx, sp, Operand::imm(top + 1)); }, "MOV loaded ESP past the stack top");
    expect_fault([&] { lea(ctx, sp, Operand::mem(4, Reg::esp, Reg::none, 1, 0xfffffffcu)); },
                 "LEA moved ESP below the stack bottom");
    expect_fault([&] { alu(ctx, Alu::Sub, sp, Operand::imm(4)); }, "SUB moved ESP below the stack bottom");
    require(ctx.gpr[esp] == bottom + 2 && ctx.eflags == (cf | 2), "Failed ESP assignment changed ESP or EFLAGS");
}

void nested_dynamic_stack_cases() {
    constexpr std::uint32_t base = 0x410000;
    constexpr std::uint32_t bottom = base + 0x1000;
    constexpr std::uint32_t top = base + 0x5003;
    constexpr std::uint32_t old_frame = 0x81234567;
    constexpr std::uint32_t outer_return = 0x401005;
    constexpr std::uint32_t inner_return = 0x401025;
    constexpr auto esp = static_cast<std::size_t>(Reg::esp);
    constexpr auto ebp = static_cast<std::size_t>(Reg::ebp);
    const auto stack_pointer = Operand::reg(Reg::esp, 4);
    const auto frame_pointer = Operand::reg(Reg::ebp, 4);
    std::array<std::byte, 0x5020> memory{};
    memory.fill(std::byte{0xa5});
    GuestContext ctx{};
    ctx.memory = memory;
    ctx.memory_base = base;
    ctx.gpr[esp] = top;
    ctx.gpr[ebp] = old_frame;
    ctx.eflags = cf | 2;
    configure_stack(ctx, bottom, top);

    call(ctx, Operand::imm(0x401010), outer_return);
    push(ctx, frame_pointer);
    mov(ctx, frame_pointer, stack_pointer);
    const auto outer_frame = ctx.gpr[ebp];
    const auto before_probe = memory;
    probe_stack(ctx, 0x1004);
    require(ctx.gpr[esp] == outer_frame && ctx.eflags == (cf | 2) && memory == before_probe,
            "A multi-page probe changed the frame before allocation");
    const auto outer_stack = allocate_stack(ctx, 0x1004, 16);
    require(outer_stack == base + 0x3ff0 && memory == before_probe,
            "Outer dynamic allocation did not align ESP without changing stored bytes");

    constexpr auto across_page = base + 0x3fff;
    write_stack(ctx, across_page, 0x76543210);
    constexpr std::array expected_bytes{std::byte{0x10}, std::byte{0x32}, std::byte{0x54}, std::byte{0x76}};
    for (std::size_t index = 0; index < expected_bytes.size(); ++index) {
        require(memory[across_page - base + index] == expected_bytes[index],
                "Unaligned stack write did not preserve little-endian order across the page boundary");
    }

    call(ctx, Operand::imm(0x401030), inner_return);
    push(ctx, frame_pointer);
    mov(ctx, frame_pointer, stack_pointer);
    const auto inner_stack = allocate_stack(ctx, 0x2003, 16);
    require(inner_stack == base + 0x1fe0, "Nested dynamic allocation did not align ESP across pages");
    probe_stack(ctx, inner_stack - bottom);
    const auto saved_gpr = ctx.gpr;
    const auto before_fault = memory;
    const auto excess = inner_stack - bottom + 1;
    expect_memory_fault([&] { static_cast<void>(allocate_stack(ctx, excess)); }, bottom - 1, excess, true,
                        "Stack fault did not identify the attempted reservation");
    require(ctx.gpr == saved_gpr && ctx.eip == 0x401030 && ctx.eflags == (cf | 2) && memory == before_fault,
            "Rejected stack growth partially changed guest state");

    leave(ctx);
    ret(ctx);
    require(ctx.eip == inner_return && ctx.gpr[esp] == outer_stack && ctx.gpr[ebp] == outer_frame &&
            read_stack(ctx, across_page) == 0x76543210,
            "Returning from the nested frame lost the caller's dynamic stack or saved bytes");
    leave(ctx);
    ret(ctx);
    require(ctx.eip == outer_return && ctx.gpr[esp] == top && ctx.gpr[ebp] == old_frame && ctx.eflags == (cf | 2),
            "Returning from the outer dynamic frame did not restore the unaligned caller stack");
}

void guarded_probe_cases() {
    constexpr std::uint32_t base = 0x510000;
    constexpr auto bottom = base + 0x1000;
    constexpr auto top = base + 0x5003;
    constexpr auto allocation = 0x3008u;
    constexpr auto esp = static_cast<std::size_t>(Reg::esp);
    struct ProbeLog {
        std::array<std::uint32_t, 4> addresses{};
        std::size_t count{};
        std::uint32_t blocked_page{};
    } log;
    std::array<std::byte, top - base> memory{};
    memory.fill(std::byte{0x42});
    GuestContext ctx{};
    ctx.memory = memory;
    ctx.memory_base = base;
    ctx.gpr[esp] = top;
    ctx.eip = 0x401040;
    ctx.eflags = cf | 2;
    configure_stack(ctx, bottom, top);
    ctx.stack_probe_state = &log;
    ctx.allow_stack_probe = [](void* state, std::uint32_t address) {
        auto& visits = *static_cast<ProbeLog*>(state);
        visits.addresses.at(visits.count++) = address;
        return (address & ~0xfffu) != visits.blocked_page;
    };

    probe_stack(ctx, 0);
    expect_fault<std::invalid_argument>([&] { probe_stack(ctx, 1, 3); }, "A non-power-of-two page size was accepted");
    expect_fault([&] { probe_stack(ctx, top - bottom + 1); }, "An out-of-range probe was accepted");
    require(log.count == 0, "A zero-length or invalid probe called the page callback");

    const auto initial_bytes = memory;
    const auto initial_regs = ctx.gpr;
    probe_stack(ctx, allocation);
    require(log.count == 4 &&
            log.addresses == std::array{base + 0x4003, base + 0x3003, base + 0x2003, base + 0x1ffb},
            "Stack probe did not visit descending pages and the unaligned final byte");
    require(ctx.gpr == initial_regs && ctx.eip == 0x401040 && ctx.eflags == (cf | 2) && memory == initial_bytes,
            "A successful probe changed architectural state or guest bytes");

    log = {};
    log.blocked_page = base + 0x3000;
    expect_memory_fault([&] { static_cast<void>(allocate_stack(ctx, allocation, 16)); },
                        base + 0x3003, 1, false, "Rejected page did not produce the precise probe read fault");
    require(log.count == 2 && log.addresses[0] == base + 0x4003 && log.addresses[1] == base + 0x3003,
            "Stack allocation probed past the blocked page");
    require(ctx.gpr == initial_regs && ctx.eip == 0x401040 && ctx.eflags == (cf | 2) && memory == initial_bytes,
            "Rejected page changed architectural state or guest bytes");

    log = {};
    require(allocate_stack(ctx, allocation, 16) == base + 0x1ff0 &&
            log.count == 4 &&
            log.addresses == std::array{base + 0x4003, base + 0x3003, base + 0x2003, base + 0x1ff0} &&
            ctx.gpr[esp] == base + 0x1ff0 && memory == initial_bytes,
            "Retry did not probe the aligned target before committing ESP");
}

void guarded_flat_access_cases() {
    constexpr std::uint32_t base = 0x910000;
    constexpr auto guard_bottom = base + 0x1000;
    constexpr auto stack_bottom = base + 0x2000;
    constexpr auto stack_top = base + 0x3003;
    const auto flat = [](std::uint32_t address) { return Operand::mem(4, Reg::none, Reg::none, 1, address); };
    std::array<std::byte, 0x3020> memory{};
    GuestContext ctx{};
    ctx.memory = memory;
    ctx.memory_base = base;
    configure_stack(ctx, stack_bottom, stack_top, guard_bottom);
    mov(ctx, flat(guard_bottom - 4), Operand::imm(0x11223344));
    mov(ctx, flat(stack_bottom), Operand::imm(0x55667788));
    require(read(ctx, flat(guard_bottom - 4)) == 0x11223344 && read(ctx, flat(stack_bottom)) == 0x55667788,
            "Flat memory next to the guard is not accessible");
    const auto initial_bytes = memory;
    std::size_t write_events = 0;
    ctx.write_observer = &write_events;
    ctx.observe_write = [](void* state, std::uint32_t, std::uint32_t, std::size_t) {
        ++*static_cast<std::size_t*>(state);
        return true;
    };

    expect_memory_fault([&] { static_cast<void>(read(ctx, flat(guard_bottom))); },
                        guard_bottom, 4, false, "A flat load could read the stack guard");
    expect_memory_fault([&] { static_cast<void>(read(ctx, flat(guard_bottom - 1))); },
                        guard_bottom - 1, 4, false, "A flat load could cross into the stack guard");
    expect_memory_fault([&] { mov(ctx, flat(guard_bottom - 1), Operand::imm(0x12345678)); },
                        guard_bottom - 1, 4, true, "A flat store could cross into the stack guard");
    expect_memory_fault([&] { mov(ctx, flat(stack_bottom - 1), Operand::imm(0x12345678)); },
                        stack_bottom - 1, 4, true, "A flat store could cross out of the stack guard");
    require(memory == initial_bytes && write_events == 0 && !ctx.code_write_pending,
            "A rejected store partially wrote memory or notified the write observer");
}

void seh_cases() {
    constexpr std::uint32_t base = 0x6000;
    constexpr auto esp = static_cast<std::size_t>(Reg::esp);
    std::array<std::byte, 128> backing{};
    GuestContext ctx{};
    ctx.memory = backing;
    ctx.memory_base = base;
    configure_stack(ctx, base + 16, base + 128);
    ctx.gpr[esp] = base + 127;
    const auto sp = Operand::reg(Reg::esp, 4);
    const auto eax = Operand::reg(Reg::eax, 4);
    const auto fs = [](std::uint32_t offset) { return Operand::mem(4, Reg::none, Reg::none, 1, offset, Segment::fs); };
    require(read(ctx, fs(0)) == end_of_seh_chain && !current_seh_frame(ctx) &&
            read(ctx, fs(4)) == base + 128 && read(ctx, fs(8)) == base + 16, "Incorrect initial guest FS fields");
    require(read(ctx, fs(0x2c)) == 0, "Uninitialized guest FS TLS pointer was nonzero");
    ctx.tls_vector = base + 4;
    require(read(ctx, fs(0x2c)) == base + 4, "Guest FS TLS pointer did not expose the configured vector");

    const auto install = [&](std::uint32_t handler) {
        push(ctx, Operand::imm(handler));
        push(ctx, fs(0));
        mov(ctx, fs(0), sp);
        return read(ctx, fs(0));
    };
    const auto first = install(0x401020);
    const auto second = install(0x401040);
    const auto frame = current_seh_frame(ctx);
    require(frame && frame->address == second && frame->next == first && frame->handler == 0x401040,
            "Nested SEH registration lost its previous frame or handler marker");

    const auto malformed = second - 8;
    write_stack(ctx, malformed, malformed);
    expect_fault<std::invalid_argument>([&] { mov(ctx, fs(0), Operand::imm(malformed)); },
                                        "Self-referential SEH registration was accepted");
    expect_fault([&] { mov(ctx, fs(4), Operand::imm(0)); }, "Read-only guest FS stack top was overwritten");
    require(ctx.gpr[esp] == second && read(ctx, fs(0)) == second, "Failed SEH registration changed ESP or FS:[0]");

    pop(ctx, fs(0));
    pop(ctx, eax);
    require(read(ctx, fs(0)) == first && ctx.gpr[esp] == first, "POP FS:[0] did not restore the older registration");
    pop(ctx, fs(0));
    pop(ctx, eax);
    require(!current_seh_frame(ctx) && ctx.gpr[esp] == base + 127,
            "Removing nested SEH markers changed the original unaligned ESP");
}

void abi_entry_cases() {
    struct Case {
        CallConvention convention;
        std::size_t register_words;
        std::uint16_t callee_bytes;
    };
    constexpr std::array cases{
        Case{CallConvention::cdecl_call, 0, 0},
        Case{CallConvention::stdcall_call, 0, 12},
        Case{CallConvention::fastcall_call, 2, 4},
        Case{CallConvention::thiscall_call, 1, 8},
    };
    constexpr std::array<std::uint32_t, 3> arguments{0x10203040u, 0x50607080u, 0x90a0b0c0u};
    constexpr std::uint32_t base = 0x8000;
    constexpr std::uint32_t top = base + 63;
    constexpr std::uint32_t entry = 0x401000;
    constexpr std::uint32_t continuation = 0x402000;
    constexpr auto esp = static_cast<std::size_t>(Reg::esp);
    constexpr auto ecx = static_cast<std::size_t>(Reg::ecx);
    constexpr auto edx = static_cast<std::size_t>(Reg::edx);
    for (const auto& test : cases) {
        std::array<std::byte, top - base> memory{};
        GuestContext ctx{};
        ctx.memory = memory;
        ctx.memory_base = base;
        configure_stack(ctx, base, top);
        ctx.gpr[esp] = top;
        ctx.gpr[ecx] = 1;
        ctx.gpr[edx] = 2;
        const CallSignature signature{test.convention, static_cast<std::uint16_t>(arguments.size())};
        enter_abi(ctx, entry, continuation, signature, arguments);

        const auto stack_words = arguments.size() - test.register_words;
        const auto stack_bytes = static_cast<std::uint32_t>(sizeof(std::uint32_t) * stack_words);
        const auto entry_sp = top - 4 - stack_bytes;
        require(ctx.eip == entry && ctx.gpr[esp] == entry_sp && read_stack(ctx, entry_sp) == continuation,
                "ABI entry did not build the unaligned return frame");
        require(ctx.gpr[ecx] == (test.register_words >= 1 ? arguments[0] : 1) &&
                ctx.gpr[edx] == (test.register_words >= 2 ? arguments[1] : 2),
                "ABI convention did not use the expected argument registers");
        for (std::size_t index = test.register_words; index < arguments.size(); ++index) {
            const auto offset = static_cast<std::uint32_t>(4 * (1 + index - test.register_words));
            require(read_stack(ctx, entry_sp + offset) == arguments[index], "ABI guest stack argument order changed");
        }

        const auto wrong_cleanup = static_cast<std::uint16_t>(test.callee_bytes + 4);
        expect_fault<std::invalid_argument>([&] { ret_abi(ctx, wrong_cleanup, signature); },
                                            "ABI return accepted mismatched callee cleanup");
        require(ctx.gpr[esp] == entry_sp && ctx.eip == entry, "Rejected callee cleanup changed ESP or EIP");
        ret_abi(ctx, test.callee_bytes, signature);
        const auto returned_sp = top - stack_bytes + test.callee_bytes;
        require(ctx.eip == continuation && ctx.gpr[esp] == returned_sp, "ABI return used incorrect callee cleanup");
        --ctx.gpr[esp];
        expect_fault<std::runtime_error>([&] { finish_abi_entry(ctx, top, signature); },
                                         "ABI exit accepted a mismatched stack pointer");
        require(ctx.gpr[esp] == returned_sp - 1, "Rejected ABI exit changed ESP");
        ++ctx.gpr[esp];
        finish_abi_entry(ctx, top, signature);
        require(ctx.gpr[esp] == top, "ABI exit did not finish caller cleanup");
    }
}

void x87_wait_cases() {
    GuestContext ctx;
    x87_wait(ctx);
    ctx.x87.control = 0x037e;
    x87_fstp(ctx, 0);
    x87_fnstsw(ctx, Operand::reg(Reg::eax, 2));
    require(ctx.gpr[0] == 0x80c1 && ctx.x87.tag == 0xffff,
            "No-wait status did not observe the pending x87 stack fault");
    const auto pending = ctx.x87;
    expect_fault<std::runtime_error>([&] { x87_wait(ctx); }, "WAIT failed to deliver the pending x87 fault");
    require(ctx.x87.status == pending.status && ctx.x87.tag == pending.tag &&
            ctx.x87.registers == pending.registers, "WAIT changed the pending x87 state");
}

} // namespace

int main() {
    try {
        arithmetic_cases();
        stack_cases();
        control_transfer_cases();
        frame_cases();
        nested_dynamic_stack_cases();
        guarded_probe_cases();
        guarded_flat_access_cases();
        seh_cases();
        abi_entry_cases();
        x87_wait_cases();
        std::puts("PASS: x86 edge flags, guarded stacks, nested page probes, SEH markers and call conventions");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
