#include "x86_lift_runtime.hpp"

#include <algorithm>
#include <bit>
#include <format>
#include <optional>

namespace pirates::x86 {
namespace {

constexpr std::uint32_t cf = 1u << 0;
constexpr std::uint32_t pf = 1u << 2;
constexpr std::uint32_t af = 1u << 4;
constexpr std::uint32_t zf = 1u << 6;
constexpr std::uint32_t sf = 1u << 7;
constexpr std::uint32_t of = 1u << 11;
constexpr std::uint32_t szp = sf | zf | pf;
constexpr std::uint32_t arithmetic_flags = cf | pf | af | zf | sf | of;
constexpr auto esp = static_cast<std::size_t>(Reg::esp);
constexpr auto ebp = static_cast<std::size_t>(Reg::ebp);
constexpr auto ecx = static_cast<std::size_t>(Reg::ecx);
constexpr std::uint64_t address_limit = std::uint64_t{1} << 32;

unsigned bit_count(std::uint8_t bytes) {
    if (bytes != 1 && bytes != 2 && bytes != 4) {
        throw std::invalid_argument("x86 operand width must be 1, 2, or 4 bytes");
    }
    return 8u * bytes;
}

std::uint32_t mask_for(unsigned bits) {
    return static_cast<std::uint32_t>((std::uint64_t{1} << bits) - 1);
}

std::uint32_t flag(bool set, std::uint32_t bit) noexcept { return set ? bit : 0; }

std::uint32_t value_flags(std::uint32_t value, std::uint32_t sign) noexcept {
    return flag((value & sign) != 0, sf) | flag(value == 0, zf)
        | flag((std::popcount(value & 0xffu) & 1) == 0, pf);
}

void set_flags(GuestContext& ctx, std::uint32_t touched, std::uint32_t flags) noexcept {
    ctx.eflags = (ctx.eflags & ~touched) | (flags & touched);
}

std::int64_t signed_value(std::uint32_t value, unsigned bits) {
    const auto sign = std::int64_t{1} << (bits - 1);
    return (value & static_cast<std::uint32_t>(sign)) ? std::int64_t{value} - 2 * sign : value;
}

bool overflowed(std::int64_t value, unsigned bits) {
    const auto sign = std::int64_t{1} << (bits - 1);
    return value < -sign || value >= sign;
}

std::uint32_t effective_address(const GuestContext& ctx, Operand operand,
                                std::optional<std::uint32_t> next_esp = {}) {
    const auto get = [&](Reg name) -> std::uint32_t {
        if (name == Reg::none) {
            return 0;
        }
        if (name == Reg::esp && next_esp) {
            return *next_esp;
        }
        return ctx.gpr.at(static_cast<std::size_t>(name));
    };
    if (operand.scale != 1 && operand.scale != 2 && operand.scale != 4 && operand.scale != 8) {
        throw std::invalid_argument("Invalid x86 effective-address scale");
    }
    return get(operand.base) + get(operand.index) * operand.scale + operand.value;
}

std::size_t memory_offset(const GuestContext& ctx, std::uint32_t address,
                          std::size_t bytes, bool writing) {
    if (address < ctx.memory_base || bytes > address_limit - address) {
        throw GuestMemoryFault(address, bytes, writing);
    }
    if (bytes && ctx.stack_guard_bottom && address < ctx.stack_bottom &&
        std::uint64_t{address} + bytes > *ctx.stack_guard_bottom) {
        throw GuestMemoryFault(address, bytes, writing);
    }
    const auto offset = static_cast<std::size_t>(address - ctx.memory_base);
    if (offset > ctx.memory.size() || bytes > ctx.memory.size() - offset) {
        throw GuestMemoryFault(address, bytes, writing);
    }
    return offset;
}

template<class Word = std::uint32_t>
Word load(const GuestContext& ctx, std::uint32_t address, std::uint8_t bytes) {
    const auto offset = memory_offset(ctx, address, bytes, false);
    Word value{};
    for (unsigned i = 0; i < bytes; ++i) {
        value |= std::to_integer<Word>(ctx.memory[offset + i]) << (8 * i);
    }
    return value;
}

void store(GuestContext& ctx, std::uint32_t address, std::uint8_t bytes, std::uint32_t value) {
    const auto offset = memory_offset(ctx, address, bytes, true);
    for (unsigned i = 0; i < bytes; ++i) {
        ctx.memory[offset + i] = static_cast<std::byte>((value >> (8 * i)) & 0xffu);
    }
    if (ctx.observe_write && ctx.observe_write(ctx.write_observer, ctx.eip, address, bytes)) {
        ctx.code_write_pending = true;
    }
}

void require_register(Operand operand, unsigned bits) {
    if (operand.base == Reg::none || (operand.shift && (bits != 8 || operand.shift != 8 ||
                                                       operand.base > Reg::ebx))) {
        throw std::invalid_argument("Invalid x86 register slice");
    }
}

bool bounded_stack(const GuestContext& ctx) noexcept {
    return ctx.stack_bottom < ctx.stack_top;
}

std::uint32_t read_fs(const GuestContext& ctx, std::uint32_t offset, std::uint8_t width) {
    if (width == 4) {
        switch (offset) {
        case 0: return ctx.seh_head;
        case 4: return ctx.stack_top;
        case 8: return ctx.stack_bottom;
        case 0x2c: return ctx.tls_vector;
        }
    }
    throw GuestMemoryFault(offset, width, false);
}

void write(GuestContext& ctx, Operand dst, std::uint32_t value,
           std::optional<std::uint32_t> next_esp = {}) {
    const auto bits = bit_count(dst.bytes);
    switch (dst.kind) {
    case Operand::Kind::reg: {
        require_register(dst, bits);
        auto& reg = ctx.gpr.at(static_cast<std::size_t>(dst.base));
        const auto mask = mask_for(bits) << dst.shift;
        const auto prior = dst.base == Reg::esp && next_esp ? *next_esp : reg;
        const auto result = (prior & ~mask) | ((value << dst.shift) & mask);
        if (dst.base == Reg::esp && bounded_stack(ctx)) {
            check_stack(ctx, result, 0);
        }
        reg = result;
        break;
    }
    case Operand::Kind::memory: {
        const auto address = effective_address(ctx, dst, next_esp);
        if (dst.segment == Segment::fs) {
            if (dst.bytes != 4 || address != 0) {
                throw GuestMemoryFault(address, dst.bytes, true);
            }
            set_seh_head(ctx, value);
        } else {
            store(ctx, address, dst.bytes, value);
        }
        break;
    }
    case Operand::Kind::immediate:
        throw std::invalid_argument("An immediate is not a writable x86 operand");
    }
}

void require_stack_width(std::uint8_t width) {
    if (width != 2 && width != 4) {
        throw std::invalid_argument("x86 stack operand width must be 2 or 4 bytes");
    }
}

void push_value(GuestContext& ctx, std::uint32_t value, std::uint8_t width) {
    require_stack_width(width);
    if (bounded_stack(ctx)) {
        check_stack(ctx, ctx.gpr[esp], 0, true);
    }
    const auto next = ctx.gpr[esp] - width;
    write_stack(ctx, next, value, width);
    ctx.gpr[esp] = next;
}

std::uint32_t allocation_start(const GuestContext& ctx, std::uint32_t bytes, std::uint32_t alignment) {
    if (!std::has_single_bit(alignment)) {
        throw std::invalid_argument("Guest stack alignment must be a power of two");
    }
    const auto previous = ctx.gpr[esp];
    if (bytes > previous) {
        throw GuestMemoryFault(previous, bytes, true);
    }
    const auto target = (previous - bytes) & ~(alignment - 1);
    check_stack(ctx, target, previous - target, true);
    return target;
}

void touch_stack_byte(const GuestContext& ctx, std::uint32_t address) {
    const auto offset = memory_offset(ctx, address, 1, false);
    if (ctx.allow_stack_probe && !ctx.allow_stack_probe(ctx.stack_probe_state, address)) {
        throw GuestMemoryFault(address, 1, false);
    }
    const volatile std::byte* probe = ctx.memory.data() + offset;
    static_cast<void>(*probe);
}

void touch_stack_pages(const GuestContext& ctx, std::uint32_t target, std::uint32_t page_size) {
    if (!std::has_single_bit(page_size)) {
        throw std::invalid_argument("Guest stack probe page size must be a power of two");
    }
    for (auto address = ctx.gpr[esp]; address > target;) {
        address -= std::min(page_size, address - target);
        touch_stack_byte(ctx, address);
    }
}

void shift(GuestContext& ctx, Alu op, Operand dst, std::uint32_t value, unsigned bits, unsigned count) {
    if (!count) {
        return;
    }

    const auto sign = std::uint32_t{1} << (bits - 1);
    const auto mask = mask_for(bits);
    unsigned steps = count;
    if (op == Alu::Rol || op == Alu::Ror) {
        steps %= bits;
        const bool left = op == Alu::Rol;
        // A full-width rotate leaves the value unchanged but still defines CF.
        if (steps) {
            value = left ? ((value << steps) | (value >> (bits - steps))) & mask
                         : ((value >> steps) | (value << (bits - steps))) & mask;
        }
        const auto carry = left ? value & 1u : (value & sign) != 0;
        const auto overflow = left ? ((value & sign) != 0) != (carry != 0)
                                   : ((value ^ (value << 1)) & sign) != 0;
        write(ctx, dst, value);
        set_flags(ctx, cf | flag(count == 1, of), flag(carry != 0, cf) | flag(overflow, of));
        return;
    }
    if (op == Alu::Rcl || op == Alu::Rcr) {
        const auto width = bits + 1;
        steps %= width;
        if (!steps) {
            return;
        }
        const auto ring_mask = (std::uint64_t{1} << width) - 1;
        const auto ring = (std::uint64_t{value} << 1) | static_cast<std::uint64_t>((ctx.eflags & cf) != 0);
        const auto left = op == Alu::Rcl;
        const auto rotated = (left ? (ring << steps) | (ring >> (width - steps))
                                   : (ring >> steps) | (ring << (width - steps))) & ring_mask;
        value = static_cast<std::uint32_t>(rotated >> 1);
        const bool carry = (rotated & 1) != 0;
        const bool overflow = left ? ((value & sign) != 0) != carry
                                   : ((value ^ (value << 1)) & sign) != 0;
        write(ctx, dst, value);
        set_flags(ctx, cf | flag(count == 1, of), flag(carry, cf) | flag(overflow, of));
        return;
    }

    const auto original = value;
    bool carry{};
    switch (op) {
    case Alu::Shl:
        carry = count <= bits && ((value >> (bits - count)) & 1u) != 0;
        value = count < bits ? (value << count) & mask : 0;
        break;
    case Alu::Shr:
        carry = count <= bits && ((value >> (count - 1)) & 1u) != 0;
        value = count < bits ? value >> count : 0;
        break;
    case Alu::Sar:
        carry = ((value >> (std::min(count, bits) - 1)) & 1u) != 0;
        value = static_cast<std::uint32_t>(signed_value(value, bits) >> count) & mask;
        break;
    default:
        throw std::logic_error("Expected an x86 shift");
    }
    const bool overflow = op == Alu::Shl ? ((value & sign) != 0) != carry
                                        : op == Alu::Shr && (original & sign) != 0;
    write(ctx, dst, value);
    set_flags(ctx, szp | flag(op == Alu::Sar || count < bits, cf) | flag(count == 1, of),
              value_flags(value, sign) | flag(carry, cf) | flag(overflow, of));
}

} // namespace

GuestMemoryFault::GuestMemoryFault(std::uint32_t address_, std::size_t bytes_, bool writing_)
    : std::out_of_range(std::format("Guest memory {} at 0x{:08X} ({} bytes) is unmapped",
                                   writing_ ? "write" : "read", address_, bytes_)),
      address(address_), bytes(bytes_), writing(writing_) {}

void raise_illegal_instruction() {
    throw GuestIllegalInstruction{};
}

std::uint32_t read(const GuestContext& ctx, Operand src) {
    const auto bits = bit_count(src.bytes);
    switch (src.kind) {
    case Operand::Kind::reg:
        require_register(src, bits);
        return (ctx.gpr.at(static_cast<std::size_t>(src.base)) >> src.shift) & mask_for(bits);
    case Operand::Kind::memory: {
        const auto address = effective_address(ctx, src);
        return src.segment == Segment::fs ? read_fs(ctx, address, src.bytes) : load(ctx, address, src.bytes);
    }
    case Operand::Kind::immediate:
        return src.value & mask_for(bits);
    }
    throw std::invalid_argument("Invalid x86 operand kind");
}

std::uint64_t read_memory_qword(const GuestContext& ctx, Operand src) {
    if (src.kind != Operand::Kind::memory || src.bytes != 8 || src.segment != Segment::flat) {
        throw std::invalid_argument("x86 qword reads require a flat 8-byte memory operand");
    }
    return load<std::uint64_t>(ctx, effective_address(ctx, src), src.bytes);
}

std::span<const std::byte, 10> read_memory_tbyte(const GuestContext& ctx, Operand src) {
    if (src.kind != Operand::Kind::memory || src.bytes != 10 || src.segment != Segment::flat) {
        throw std::invalid_argument("x86 tbyte reads require a flat 10-byte memory operand");
    }
    const auto offset = memory_offset(ctx, effective_address(ctx, src), src.bytes, false);
    return std::span<const std::byte, 10>{ctx.memory.data() + offset, 10};
}

void mov(GuestContext& ctx, Operand dst, Operand src) {
    write(ctx, dst, read(ctx, src));
}

void conditional_move(GuestContext& ctx, Condition code, Operand dst, Operand src) {
    // CMOV reads a memory source even when the predicate is false.
    const auto value = read(ctx, src);
    if (condition(ctx, code)) {
        write(ctx, dst, value);
    }
}

void set_condition(GuestContext& ctx, Condition code, Operand dst) {
    write(ctx, dst, condition(ctx, code));
}

void mov_extend(GuestContext& ctx, Operand dst, Operand src, bool sign) {
    const auto value = read(ctx, src);
    write(ctx, dst, sign ? static_cast<std::uint32_t>(signed_value(value, bit_count(src.bytes))) : value);
}

void lea(GuestContext& ctx, Operand dst, Operand src) {
    if (src.kind != Operand::Kind::memory) {
        throw std::invalid_argument("LEA requires a memory-form source");
    }
    write(ctx, dst, effective_address(ctx, src));
}

void alu(GuestContext& ctx, Alu op, Operand dst, Operand src) {
    const auto bits = bit_count(dst.bytes);
    const auto mask = mask_for(bits);
    const auto sign = std::uint32_t{1} << (bits - 1);
    auto left = read(ctx, dst);
    auto right = read(ctx, src) & mask;
    std::uint32_t value{};
    std::uint32_t changed = arithmetic_flags;
    std::uint32_t flags{};
    const bool carry_in = (ctx.eflags & cf) != 0;
    bool carry{};
    bool overflow{};

    switch (op) {
    case Alu::Add:
    case Alu::Adc:
    case Alu::Inc: {
        if (op == Alu::Inc) {
            right = 1;
            changed &= ~cf;
        }
        const auto carry_add = op == Alu::Adc && carry_in ? 1u : 0u;
        const auto wide = std::uint64_t{left} + right + carry_add;
        value = static_cast<std::uint32_t>(wide) & mask;
        carry = wide > mask;
        overflow = overflowed(signed_value(left, bits) + signed_value(right, bits) + carry_add, bits);
        break;
    }
    case Alu::Sub:
    case Alu::Sbb:
    case Alu::Cmp:
    case Alu::Dec:
    case Alu::Neg: {
        if (op == Alu::Dec) {
            right = 1;
            changed &= ~cf;
        } else if (op == Alu::Neg) {
            right = left;
            left = 0;
        }
        const auto borrow = op == Alu::Sbb && carry_in ? 1u : 0u;
        value = (left - right - borrow) & mask;
        carry = std::uint64_t{left} < std::uint64_t{right} + borrow;
        overflow = overflowed(signed_value(left, bits) - signed_value(right, bits) - borrow, bits);
        break;
    }
    case Alu::And:
    case Alu::Test:
    case Alu::Or:
    case Alu::Xor:
        changed &= ~af;
        value = op == Alu::Or ? left | right : op == Alu::Xor ? left ^ right : left & right;
        break;
    case Alu::Not:
        write(ctx, dst, ~left);
        return;
    case Alu::Shl:
    case Alu::Shr:
    case Alu::Sar:
    case Alu::Rol:
    case Alu::Ror:
    case Alu::Rcl:
    case Alu::Rcr:
        shift(ctx, op, dst, left, bits, right & 31u);
        return;
    }
    flags = value_flags(value, sign) | flag(carry, cf) | flag(overflow, of)
        | flag(((left ^ right ^ value) & 0x10u) != 0, af);
    if (op != Alu::Cmp && op != Alu::Test) {
        write(ctx, dst, value);
    }
    set_flags(ctx, changed, flags);
}

void imul(GuestContext& ctx, Operand dst, Operand left, Operand right) {
    const auto bits = bit_count(dst.bytes);
    const auto product = signed_value(read(ctx, left), bit_count(left.bytes))
        * signed_value(read(ctx, right), bit_count(right.bytes));
    write(ctx, dst, static_cast<std::uint32_t>(product));
    set_flags(ctx, cf | of, flag(overflowed(product, bits), cf | of));
}

void configure_stack(GuestContext& ctx, std::uint32_t bottom, std::uint32_t top,
                     std::optional<std::uint32_t> guard_bottom) {
    if (bottom >= top) {
        throw std::invalid_argument("Guest stack bounds must form a nonempty range");
    }
    static_cast<void>(memory_offset(ctx, bottom, top - bottom, true));
    if (guard_bottom && (*guard_bottom < ctx.memory_base || *guard_bottom >= bottom)) {
        throw std::invalid_argument("Guest stack guard must precede the stack in guest memory");
    }
    if (ctx.seh_head != end_of_seh_chain) {
        throw std::invalid_argument("Cannot reconfigure the guest stack with an active SEH registration");
    }
    ctx.stack_bottom = bottom;
    ctx.stack_top = top;
    ctx.stack_guard_bottom = guard_bottom;
}

void check_stack(const GuestContext& ctx, std::uint32_t address, std::size_t bytes, bool writing) {
    if (bounded_stack(ctx) && (address < ctx.stack_bottom || address > ctx.stack_top ||
                               bytes > ctx.stack_top - address)) {
        throw GuestMemoryFault(address, bytes, writing);
    }
    static_cast<void>(memory_offset(ctx, address, bytes, writing));
}

std::uint32_t read_stack(const GuestContext& ctx, std::uint32_t address, std::uint8_t width) {
    static_cast<void>(bit_count(width));
    check_stack(ctx, address, width);
    return load(ctx, address, width);
}

void write_stack(GuestContext& ctx, std::uint32_t address, std::uint32_t value, std::uint8_t width) {
    static_cast<void>(bit_count(width));
    check_stack(ctx, address, width, true);
    store(ctx, address, width, value);
}

void probe_stack(const GuestContext& ctx, std::uint32_t bytes, std::uint32_t page_size) {
    touch_stack_pages(ctx, allocation_start(ctx, bytes, 1), page_size);
}

std::uint32_t allocate_stack(GuestContext& ctx, std::uint32_t bytes, std::uint32_t alignment,
                             std::uint32_t page_size) {
    const auto target = allocation_start(ctx, bytes, alignment);
    touch_stack_pages(ctx, target, page_size);
    ctx.gpr[esp] = target;
    return target;
}

void return_stack_probe(GuestContext& ctx, std::uint32_t alignment) {
    constexpr auto eax = static_cast<std::size_t>(Reg::eax);
    constexpr std::uint32_t word = 4;
    constexpr std::uint32_t page = 4096;
    if (!std::has_single_bit(alignment)) {
        throw std::invalid_argument("Guest stack alignment must be a power of two");
    }
    const auto entry = ctx.gpr[esp];
    const auto requested = ctx.gpr[eax];
    const auto caller = std::uint64_t{entry} + word;
    if (entry < word || caller >= address_limit || requested > caller) {
        throw GuestMemoryFault(entry, requested, true);
    }
    const auto target = static_cast<std::uint32_t>(caller - requested) & ~(alignment - 1);
    if (target < word) {
        throw GuestMemoryFault(entry, requested, true);
    }
    const auto saved_ecx = entry - word;
    const auto return_slot = target - word;
    const auto first = std::min(saved_ecx, return_slot);
    check_stack(ctx, first, static_cast<std::uint32_t>(caller) - first, true);
    const auto continuation = read_stack(ctx, entry);
    auto page_address = saved_ecx & ~(page - 1);
    while (return_slot < page_address) {
        page_address -= page;
        touch_stack_byte(ctx, page_address);
    }

    // The x86 ntdll helpers move the return address below the allocated frame.
    write_stack(ctx, saved_ecx, ctx.gpr[ecx]);
    write_stack(ctx, return_slot, continuation);
    alu(ctx, Alu::Cmp, Operand::imm(return_slot), Operand::imm(page_address));
    const auto instruction = ctx.eip;
    ctx.gpr[eax] = continuation;
    ctx.gpr[esp] = target;
    ctx.eip = continuation;
    ctx.last_control_pc = instruction;
    if (ctx.observe_transfer) {
        ctx.observe_transfer(ctx.transfer_observer, {ControlTransferKind::return_, instruction, continuation,
                                                     continuation, entry});
    }
}

SehFrame read_seh_frame(const GuestContext& ctx, std::uint32_t address) {
    check_stack(ctx, address, 8);
    const auto next = read_stack(ctx, address);
    if (next != end_of_seh_chain) {
        if (next < std::uint64_t{address} + 8) {
            throw std::invalid_argument("Guest SEH registration does not link to an older frame");
        }
        check_stack(ctx, next, 8);
    }
    return {address, next, read_stack(ctx, address + 4)};
}

void set_seh_head(GuestContext& ctx, std::uint32_t address) {
    if (address != end_of_seh_chain) {
        static_cast<void>(read_seh_frame(ctx, address));
    }
    ctx.seh_head = address;
}

std::optional<SehFrame> current_seh_frame(const GuestContext& ctx) {
    if (ctx.seh_head == end_of_seh_chain) {
        return std::nullopt;
    }
    return read_seh_frame(ctx, ctx.seh_head);
}

void push(GuestContext& ctx, Operand src) {
    push_value(ctx, read(ctx, src), src.bytes);
}

void pop(GuestContext& ctx, Operand dst) {
    require_stack_width(dst.bytes);
    const auto previous = ctx.gpr[esp];
    const auto value = read_stack(ctx, previous, dst.bytes);
    const auto next = previous + dst.bytes;
    // An ESP-based destination uses the stack pointer after the increment.
    write(ctx, dst, value, next);
    if (dst.kind != Operand::Kind::reg || dst.base != Reg::esp) {
        ctx.gpr[esp] = next;
    }
}

void leave(GuestContext& ctx, std::uint8_t width) {
    require_stack_width(width);
    const auto previous = ctx.gpr[ebp];
    const auto value = read_stack(ctx, previous, width);
    write(ctx, Operand::reg(Reg::ebp, width), value);
    ctx.gpr[esp] = previous + width;
}

void call(GuestContext& ctx, Operand target, std::uint32_t return_va, std::uint8_t width) {
    const auto instruction = ctx.eip;
    const auto address = read(ctx, target);
    push_value(ctx, return_va, width);
    const auto mask = mask_for(bit_count(width));
    ctx.last_control_pc = instruction;
    ctx.eip = address & mask;
    if (ctx.observe_transfer) {
        ctx.observe_transfer(ctx.transfer_observer, {ControlTransferKind::call, instruction, ctx.eip,
                                                      return_va & mask, ctx.gpr[esp]});
    }
}

void ret(GuestContext& ctx, std::uint16_t discard, std::uint8_t width) {
    require_stack_width(width);
    const auto instruction = ctx.eip;
    const auto previous = ctx.gpr[esp];
    if (bounded_stack(ctx)) {
        check_stack(ctx, previous, width + discard);
    }
    ctx.eip = read_stack(ctx, previous, width);
    ctx.last_control_pc = instruction;
    ctx.gpr[esp] = previous + width + discard;
    if (ctx.observe_transfer) {
        ctx.observe_transfer(ctx.transfer_observer, {ControlTransferKind::return_, instruction, ctx.eip,
                                                      ctx.eip, previous});
    }
}

void sahf(GuestContext& ctx) noexcept {
    const auto ah = ctx.gpr[static_cast<std::size_t>(Reg::eax)] >> 8;
    constexpr auto transferred = sf | zf | af | pf | cf;
    set_flags(ctx, 0xffu, (ah & transferred) | 2u);
}

bool condition(const GuestContext& ctx, Condition code) noexcept {
    const bool carry = (ctx.eflags & cf) != 0;
    const bool parity = (ctx.eflags & pf) != 0;
    const bool zero = (ctx.eflags & zf) != 0;
    const bool sign = (ctx.eflags & sf) != 0;
    const bool overflow = (ctx.eflags & of) != 0;
    switch (code) {
    case Condition::O: return overflow;
    case Condition::No: return !overflow;
    case Condition::B: return carry;
    case Condition::Ae: return !carry;
    case Condition::E: return zero;
    case Condition::Ne: return !zero;
    case Condition::Be: return carry || zero;
    case Condition::A: return !carry && !zero;
    case Condition::S: return sign;
    case Condition::Ns: return !sign;
    case Condition::P: return parity;
    case Condition::Np: return !parity;
    case Condition::L: return sign != overflow;
    case Condition::Ge: return sign == overflow;
    case Condition::Le: return zero || sign != overflow;
    case Condition::G: return !zero && sign == overflow;
    case Condition::Cxz: return (ctx.gpr[ecx] & 0xffffu) == 0;
    case Condition::Ecxz: return ctx.gpr[ecx] == 0;
    }
    return false;
}

} // namespace pirates::x86
