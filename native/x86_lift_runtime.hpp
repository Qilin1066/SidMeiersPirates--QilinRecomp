#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>

namespace pirates::x86 {

enum class Reg : std::uint8_t { eax, ecx, edx, ebx, esp, ebp, esi, edi, none };

enum class Alu : std::uint8_t {
    Add, Adc, Sub, Sbb, Cmp, Test, And, Or, Xor, Inc, Dec, Neg, Not, Shl, Shr, Sar, Rol, Ror, Rcl, Rcr
};

enum class Condition : std::uint8_t { O, No, B, Ae, E, Ne, Be, A, S, Ns, P, Np, L, Ge, Le, G, Cxz, Ecxz };

enum class Segment : std::uint8_t { flat, fs };

inline constexpr std::uint32_t end_of_seh_chain = 0xffffffffu;

struct SehFrame {
    std::uint32_t address;
    std::uint32_t next;
    std::uint32_t handler;
};

struct X87State {
    std::array<std::array<std::byte, 10>, 8> registers{};
    std::uint16_t control{0x037f};
    std::uint16_t status{};
    std::uint16_t tag{0xffff};
    std::uint16_t opcode{};
    std::uint32_t instruction_pointer{};
    std::uint32_t data_pointer{};
};

struct SseState {
    std::array<std::array<std::byte, 16>, 8> xmm{};
    std::uint32_t mxcsr{0x1f80};
};

enum class ControlTransferKind : std::uint8_t { call, return_ };

struct ControlTransfer {
    ControlTransferKind kind;
    std::uint32_t instruction;
    std::uint32_t target;
    std::uint32_t return_address;
    std::uint32_t frame_esp;
};

struct GuestContext {
    struct TailDispatch {
        std::uint32_t eip{};
        bool (*program)(GuestContext&){};
        void (*block)(GuestContext&){};
    };

    std::array<std::uint32_t, 8> gpr{};
    std::uint32_t eip{};
    std::uint32_t eflags{2};
    X87State x87{};
    SseState sse{};
    std::span<std::byte> memory{};
    std::uint32_t memory_base{};
    std::uint32_t stack_bottom{};
    std::uint32_t stack_top{};
    std::uint32_t tls_vector{};
    std::uint32_t seh_head{end_of_seh_chain};
    void* transfer_observer{};
    void (*observe_transfer)(void*, const ControlTransfer&) = nullptr;
    void* write_observer{};
    bool (*observe_write)(void*, std::uint32_t pc, std::uint32_t address, std::size_t size) = nullptr;
    std::uint32_t last_control_pc{};
    bool code_write_pending{};
    TailDispatch tail_dispatch{};
    std::optional<std::uint32_t> stack_guard_bottom;
    void* stack_probe_state{};
    bool (*allow_stack_probe)(void*, std::uint32_t address){};
};

struct Operand {
    enum class Kind : std::uint8_t { reg, memory, immediate };

    static constexpr Operand reg(Reg name, std::uint8_t bytes, std::uint8_t shift = 0) {
        return {Kind::reg, name, Reg::none, 0, bytes, 1, shift};
    }

    static constexpr Operand mem(std::uint8_t bytes, Reg base, Reg index, std::uint8_t scale,
                                 std::uint32_t displacement, Segment segment = Segment::flat) {
        return {Kind::memory, base, index, displacement, bytes, scale, 0, segment};
    }

    static constexpr Operand imm(std::uint32_t value, std::uint8_t bytes = 4) {
        return {Kind::immediate, Reg::none, Reg::none, value, bytes, 1, 0};
    }

    Kind kind{Kind::immediate};
    Reg base{Reg::none};
    Reg index{Reg::none};
    std::uint32_t value{};
    std::uint8_t bytes{4};
    std::uint8_t scale{1};
    std::uint8_t shift{};
    Segment segment{Segment::flat};
};

class GuestMemoryFault final : public std::out_of_range {
public:
    GuestMemoryFault(std::uint32_t address, std::size_t bytes, bool writing);

    std::uint32_t address;
    std::size_t bytes;
    bool writing;
};

class GuestIllegalInstruction final : public std::runtime_error {
public:
    GuestIllegalInstruction() : std::runtime_error("Guest illegal instruction") {}
};

void raise_illegal_instruction();

[[nodiscard]] std::uint32_t read(const GuestContext& ctx, Operand src);
[[nodiscard]] std::uint64_t read_memory_qword(const GuestContext& ctx, Operand src);
[[nodiscard]] std::span<const std::byte, 10> read_memory_tbyte(const GuestContext& ctx, Operand src);
void mov(GuestContext& ctx, Operand dst, Operand src);
void conditional_move(GuestContext& ctx, Condition code, Operand dst, Operand src);
void set_condition(GuestContext& ctx, Condition code, Operand dst);
void mov_extend(GuestContext& ctx, Operand dst, Operand src, bool sign);
void lea(GuestContext& ctx, Operand dst, Operand src);
void alu(GuestContext& ctx, Alu op, Operand dst, Operand src = {});
void imul(GuestContext& ctx, Operand dst, Operand left, Operand right);

// Stack intervals use absolute guest addresses. The top is a valid empty ESP.
void configure_stack(GuestContext& ctx, std::uint32_t bottom, std::uint32_t top,
                     std::optional<std::uint32_t> guard_bottom = {});
void check_stack(const GuestContext& ctx, std::uint32_t address, std::size_t bytes, bool writing = false);
[[nodiscard]] std::uint32_t read_stack(const GuestContext& ctx, std::uint32_t address, std::uint8_t width = 4);
void write_stack(GuestContext& ctx, std::uint32_t address, std::uint32_t value, std::uint8_t width = 4);
void probe_stack(const GuestContext& ctx, std::uint32_t bytes, std::uint32_t page_size = 4096);
std::uint32_t allocate_stack(GuestContext& ctx, std::uint32_t bytes, std::uint32_t alignment = 1,
                             std::uint32_t page_size = 4096);
void return_stack_probe(GuestContext& ctx, std::uint32_t alignment = 1);

void set_seh_head(GuestContext& ctx, std::uint32_t address);
[[nodiscard]] SehFrame read_seh_frame(const GuestContext& ctx, std::uint32_t address);
[[nodiscard]] std::optional<SehFrame> current_seh_frame(const GuestContext& ctx);

void push(GuestContext& ctx, Operand src);
void pop(GuestContext& ctx, Operand dst);
void leave(GuestContext& ctx, std::uint8_t width = 4);
void call(GuestContext& ctx, Operand target, std::uint32_t return_va, std::uint8_t width = 4);
void ret(GuestContext& ctx, std::uint16_t discard = 0, std::uint8_t width = 4);
void sahf(GuestContext& ctx) noexcept;
[[nodiscard]] bool condition(const GuestContext& ctx, Condition code) noexcept;

} // namespace pirates::x86
