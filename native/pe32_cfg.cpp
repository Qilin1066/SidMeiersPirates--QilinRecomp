#include "pe32_cfg.hpp"

#include <capstone/capstone.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <deque>
#include <format>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using Json = nlohmann::json;
using Rva = std::uint32_t;

enum class Flow { next, call, jump, conditional, stop };
enum Origin : unsigned { entry = 1u, exported = 2u, direct_call = 4u, prologue = 8u, configured = 16u, code_pointer = 32u,
                       data_pointer = 64u };

struct OperandMemory {
    x86_reg base;
    x86_reg index;
    int scale;
    Rva address;
};

struct CompareBound {
    x86_reg reg;
    std::uint32_t bound;
};

struct Instruction {
    Rva rva{};
    std::uint16_t size{};
    unsigned int opcode{};
    Flow flow{Flow::next};
    std::optional<Rva> direct{};
    std::optional<OperandMemory> memory{};
    std::optional<CompareBound> bound{};
    std::optional<std::uint32_t> addend{};
    std::optional<OperandMemory> byte_memory{};
    std::optional<std::uint32_t> mask_limit{};
    std::array<std::uint32_t, 2> constants{};
    x86_reg operand_reg{X86_REG_INVALID};
    x86_reg source_reg{X86_REG_INVALID};
    std::uint8_t written_registers{};
    std::uint8_t constant_count{};
    bool writes_flags{};
    bool restores_frame{};
    bool unlikely{};

    Rva end() const noexcept { return rva + size; }
};

// Bit positions follow the x86 register encoding. A partial write counts as a write to its DWORD register.
std::uint8_t register_bit(x86_reg reg) {
    switch (reg) {
    case X86_REG_EAX: case X86_REG_AX: case X86_REG_AL: case X86_REG_AH: return 1u << 0;
    case X86_REG_ECX: case X86_REG_CX: case X86_REG_CL: case X86_REG_CH: return 1u << 1;
    case X86_REG_EDX: case X86_REG_DX: case X86_REG_DL: case X86_REG_DH: return 1u << 2;
    case X86_REG_EBX: case X86_REG_BX: case X86_REG_BL: case X86_REG_BH: return 1u << 3;
    case X86_REG_ESP: case X86_REG_SP: return 1u << 4;
    case X86_REG_EBP: case X86_REG_BP: return 1u << 5;
    case X86_REG_ESI: case X86_REG_SI: return 1u << 6;
    case X86_REG_EDI: case X86_REG_DI: return 1u << 7;
    default: return 0;
    }
}

// Ring-zero, port and far-pointer instructions show that a speculative decode is reading data.
bool is_unlikely(unsigned int opcode) {
    switch (opcode) {
    case X86_INS_IN: case X86_INS_OUT: case X86_INS_INSB: case X86_INS_INSD: case X86_INS_INSW:
    case X86_INS_OUTSB: case X86_INS_OUTSD: case X86_INS_OUTSW: case X86_INS_HLT: case X86_INS_CLI:
    case X86_INS_STI: case X86_INS_LES: case X86_INS_LDS: case X86_INS_ARPL: case X86_INS_BOUND:
    case X86_INS_INTO: case X86_INS_LCALL: case X86_INS_LJMP: case X86_INS_RETF: case X86_INS_IRET:
    case X86_INS_IRETD: case X86_INS_AAA: case X86_INS_AAS: case X86_INS_AAM: case X86_INS_AAD:
    case X86_INS_DAA: case X86_INS_DAS: case X86_INS_SALC: case X86_INS_INT: case X86_INS_INT1:
        return true;
    default:
        return false;
    }
}

std::optional<std::uint32_t> address32(std::int64_t value) {
    if (value < std::numeric_limits<std::int32_t>::min() ||
        value > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(value);
}

std::optional<Rva> to_rva(std::uint32_t image_base, std::uint32_t address) {
    if (address < image_base) {
        return std::nullopt;
    }
    return address - image_base;
}

std::optional<OperandMemory> memory_operand(const cs_x86_op& operand, std::uint8_t size) {
    if (operand.type == X86_OP_MEM && operand.size == size &&
        (operand.mem.segment == X86_REG_INVALID || operand.mem.segment == X86_REG_DS)) {
        if (const auto displacement = address32(operand.mem.disp)) {
            return OperandMemory{operand.mem.base, operand.mem.index, operand.mem.scale, *displacement};
        }
    }
    return std::nullopt;
}

class Decoder {
public:
    Decoder() {
        if (cs_open(CS_ARCH_X86, CS_MODE_32, &handle_) != CS_ERR_OK) {
            throw std::runtime_error("Could not initialize the x86 decoder");
        }
        if (cs_option(handle_, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK || !(instruction_ = cs_malloc(handle_))) {
            cs_close(&handle_);
            throw std::runtime_error("Could not allocate x86 decoder detail");
        }
    }

    ~Decoder() {
        cs_free(instruction_, 1);
        cs_close(&handle_);
    }

    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    std::optional<Instruction> decode(Rva rva, std::uint32_t image_base, std::span<const std::byte> bytes) {
        auto address = std::uint64_t{image_base} + rva;
        const auto* code = reinterpret_cast<const std::uint8_t*>(bytes.data());
        auto size = bytes.size();
        if (address > std::numeric_limits<std::uint32_t>::max() ||
            !cs_disasm_iter(handle_, &code, &size, &address, instruction_) ||
            std::uint64_t{rva} + instruction_->size > std::numeric_limits<Rva>::max()) {
            return std::nullopt;
        }

        const auto group = [&](std::uint8_t id) { return cs_insn_group(handle_, instruction_, id); };
        Instruction result{.rva = rva, .size = instruction_->size, .opcode = instruction_->id};
        if (group(CS_GRP_CALL)) {
            result.flow = Flow::call;
        } else if (result.opcode == X86_INS_JMP || result.opcode == X86_INS_LJMP) {
            result.flow = Flow::jump;
        } else if (group(CS_GRP_JUMP) || result.opcode == X86_INS_LOOP ||
                   result.opcode == X86_INS_LOOPE || result.opcode == X86_INS_LOOPNE) {
            result.flow = Flow::conditional;
        } else if (group(CS_GRP_RET) || group(CS_GRP_IRET) || group(CS_GRP_INT) ||
                   result.opcode == X86_INS_UD2 || result.opcode == X86_INS_HLT) {
            result.flow = Flow::stop;
        }

        const auto& x86 = instruction_->detail->x86;
        result.unlikely = is_unlikely(result.opcode);
        cs_regs registers_read{}, registers_written{};
        std::uint8_t read_count{}, write_count{};
        if (cs_regs_access(handle_, instruction_, registers_read, &read_count, registers_written, &write_count) !=
            CS_ERR_OK) {
            throw std::runtime_error("Could not query x86 register access");
        }
        for (std::uint8_t index = 0; index < write_count; ++index) {
            const auto reg = static_cast<x86_reg>(registers_written[index]);
            result.written_registers |= register_bit(reg);
            result.writes_flags |= reg == X86_REG_EFLAGS;
        }
        for (std::uint8_t index = 0; index < x86.op_count; ++index) {
            const auto& operand = x86.operands[index];
            if ((result.opcode == X86_INS_MOV || result.opcode == X86_INS_PUSH) &&
                operand.type == X86_OP_IMM && operand.size == 4 && result.constant_count < result.constants.size()) {
                result.constants[result.constant_count++] = static_cast<std::uint32_t>(operand.imm);
            }
        }
        result.restores_frame = (result.opcode == X86_INS_LEAVE && result.size == 1) ||
                                (result.opcode == X86_INS_POP && x86.op_count == 1 &&
                                 x86.operands[0].type == X86_OP_REG && x86.operands[0].reg == X86_REG_EBP);
        if (result.flow == Flow::call || result.flow == Flow::jump || result.flow == Flow::conditional) {
            // Far transfers have a different operand layout and are not local PE32 control flow.
            const auto& operand = x86.operands[0];
            if (x86.op_count == 1 && operand.type == X86_OP_IMM) {
                if (const auto value = address32(operand.imm)) {
                    result.direct = to_rva(image_base, *value);
                }
            } else if (x86.op_count == 1) {
                result.memory = memory_operand(operand, 4);
                if (result.opcode == X86_INS_JMP && operand.type == X86_OP_REG && operand.size == 4) {
                    result.operand_reg = operand.reg;
                }
            }
        } else if (x86.op_count == 2 && x86.operands[0].type == X86_OP_REG && x86.operands[0].size == 4) {
            const auto& source = x86.operands[1];
            if (result.opcode == X86_INS_MOV) {
                result.memory = memory_operand(source, 4);
                result.operand_reg = x86.operands[0].reg;
                if (source.type == X86_OP_REG) {
                    result.source_reg = source.reg;
                }
            } else if (result.opcode == X86_INS_MOVZX) {
                result.byte_memory = memory_operand(source, 1);
                result.operand_reg = x86.operands[0].reg;
            } else if (result.opcode == X86_INS_AND && source.type == X86_OP_IMM && source.imm >= 0 &&
                       source.imm < 0xffff) {
                result.mask_limit = static_cast<std::uint32_t>(source.imm);
                result.operand_reg = x86.operands[0].reg;
            } else if (result.opcode == X86_INS_ADD && source.type == X86_OP_IMM) {
                result.addend = address32(source.imm);
                result.operand_reg = x86.operands[0].reg;
            } else if (result.opcode == X86_INS_CMP && source.type == X86_OP_IMM && source.imm >= 0 &&
                       source.imm <= std::numeric_limits<std::uint32_t>::max()) {
                result.bound = CompareBound{x86.operands[0].reg, static_cast<std::uint32_t>(source.imm)};
            }
        }

        return result;
    }

private:
    csh handle_{};
    cs_insn* instruction_{};
};

struct JumpTable {
    std::optional<Rva> table_rva;
    std::vector<Rva> targets;
    bool overridden{};
    std::optional<Rva> byte_table{};
    std::uint32_t byte_count{};
    bool inferred{}; // The entries bound the table because no range check precedes the jump.
};

struct Selector {
    std::uint32_t count;
    Rva first;                     // The first instruction that the range check protects.
    std::optional<Rva> byte_table; // Maps the selector to a jump-table index.
};

struct FunctionSeed {
    unsigned origins{};
    std::vector<std::string> exports;
};

class Analysis {
public:
    Analysis(const Pe32AnalysisImage& image, std::span<const Pe32JumpTableOverride> jump_overrides);
    Json run(std::span<const Rva> extra_roots);

private:
    std::span<const std::byte> code_at(Rva rva) const;
    bool intersects_decoded(Rva start, Rva end) const;
    void schedule(Rva rva);
    void seed(Rva rva, Origin origin, std::string_view name = {});
    void discover_instructions();
    void discover();
    void find_prologues();
    bool has_frame_epilogue(Rva start, std::span<const std::byte> bytes);
    bool plausible_entry(Rva start);
    bool in_jump_table(Rva rva) const;
    bool follows_boundary(Rva rva) const;
    bool add_pointer_target(Rva rva, Origin origin, bool accept_alignment);
    bool find_code_pointers(bool accept_alignment);
    bool find_data_pointers(bool accept_alignment);
    bool never_returns(const Instruction& call);
    std::optional<JumpTable> jump_table(std::map<Rva, Instruction>::const_iterator jump) const;
    std::optional<JumpTable> inferred_table(Rva site, Rva table_rva) const;
    std::optional<Rva> table_target(std::span<const std::byte> data, std::size_t index,
                                    std::uint32_t relative_base) const;
    std::map<Rva, Instruction>::const_iterator predecessor(std::map<Rva, Instruction>::const_iterator current) const;
    std::optional<Selector> bounded_selector(std::map<Rva, Instruction>::const_iterator use, x86_reg index) const;
    std::vector<Rva> successors(const Instruction& instruction) const;
    Json make_cfg() const;

    const Pe32AnalysisImage& image_;
    Decoder decoder_;
    std::vector<const Pe32AnalysisSection*> text_;
    std::map<Rva, FunctionSeed> seeds_;
    std::map<Rva, Instruction> instructions_;
    std::map<Rva, JumpTable> tables_;
    std::map<Rva, std::span<const Rva>> jump_overrides_;
    std::set<Rva> indirect_jumps_;
    std::set<Rva> branch_targets_;
    std::set<Rva> scheduled_;
    std::set<Rva> rejected_pointers_;
    std::set<Rva> no_return_slots_;
    std::deque<Rva> work_;
};

Analysis::Analysis(const Pe32AnalysisImage& image, std::span<const Pe32JumpTableOverride> jump_overrides)
    : image_(image) {
    for (const auto& section : image_.sections) {
        if (section.executable && !section.bytes.empty()) {
            text_.push_back(&section);
        }
    }
    if (text_.empty()) {
        throw std::runtime_error("PE32 image has no file-backed executable .text section");
    }
    constexpr std::array no_return_imports{"_CxxThrowException", "exit", "_exit", "abort", "ExitProcess", "ExitThread",
                                           "?terminate@@YAXXZ", "_amsg_exit", "_endthreadex", "_purecall"};
    for (const auto& import : image_.imports) {
        if (!import.ordinal && std::ranges::find(no_return_imports, import.symbol) != no_return_imports.end()) {
            no_return_slots_.insert(import.iat_rva);
        }
    }
    for (const auto& override : jump_overrides) {
        const auto site = override.site_rva;
        if (!jump_overrides_.try_emplace(site, override.targets).second) {
            throw std::invalid_argument(std::format("Duplicate jump-table override at RVA 0x{:08x}", site));
        }
        constexpr auto index_count = std::uint64_t{1} << 30; // A scaled DWORD index wraps after this many entries.
        if (override.targets.empty() || override.targets.size() > index_count) {
            throw std::invalid_argument(std::format("Invalid jump-table override target count at RVA 0x{:08x}", site));
        }
        const auto code = code_at(site);
        const auto decoded = code.empty() ? std::nullopt : decoder_.decode(site, image_.image_base, code);
        if (!decoded || decoded->opcode != X86_INS_JMP || !decoded->memory ||
            decoded->memory->index == X86_REG_INVALID || decoded->memory->scale != 4) {
            throw std::invalid_argument(std::format("Jump-table override at RVA 0x{:08x} requires an indexed DWORD JMP", site));
        }
        for (const auto target : override.targets) {
            if (code_at(target).empty()) {
                throw std::invalid_argument(std::format("Jump-table override target RVA 0x{:08x} is outside executable .text",
                                                        target));
            }
        }
    }
}

std::span<const std::byte> Analysis::code_at(Rva rva) const {
    for (const auto* section : text_) {
        if (rva >= section->rva && rva - section->rva < section->bytes.size()) {
            return section->bytes.subspan(rva - section->rva);
        }
    }
    return {};
}

bool Analysis::intersects_decoded(Rva start, Rva end) const {
    const auto next = instructions_.lower_bound(start);
    return (next != instructions_.end() && next->first < end) ||
           (next != instructions_.begin() && std::prev(next)->second.end() > start);
}

void Analysis::schedule(Rva rva) {
    if (!code_at(rva).empty() && scheduled_.insert(rva).second) {
        work_.push_back(rva);
    }
}

void Analysis::seed(Rva rva, Origin origin, std::string_view name) {
    if (code_at(rva).empty()) {
        return;
    }
    auto& seed = seeds_[rva];
    seed.origins |= origin;
    if (!name.empty()) {
        seed.exports.emplace_back(name);
    }
    schedule(rva);
}

std::optional<JumpTable> Analysis::jump_table(std::map<Rva, Instruction>::const_iterator jump) const {
    if (const auto override = jump_overrides_.find(jump->first); override != jump_overrides_.end()) {
        const auto& memory = jump->second.memory;
        const auto table_rva = memory && memory->base == X86_REG_INVALID ? to_rva(image_.image_base, memory->address)
                                                                         : std::nullopt;
        return JumpTable{.table_rva = table_rva, .targets = {override->second.begin(), override->second.end()},
                         .overridden = true};
    }

    auto indexed = jump;
    std::uint32_t relative_base = 0;
    if (const auto target_reg = jump->second.operand_reg; target_reg != X86_REG_INVALID) {
        // CMP/JA(E), MOV reg,[index*4+table], ADD reg,base, JMP reg.
        const auto add = predecessor(jump);
        if (add == instructions_.end() || add->second.operand_reg != target_reg || !add->second.addend) {
            return std::nullopt;
        }
        indexed = predecessor(add);
        if (indexed == instructions_.end() || indexed->second.opcode != X86_INS_MOV ||
            indexed->second.operand_reg != target_reg) {
            return std::nullopt;
        }
        relative_base = *add->second.addend;
    }

    const auto& memory = indexed->second.memory;
    if (!memory || memory->base != X86_REG_INVALID || memory->index == X86_REG_INVALID || memory->scale != 4) {
        return std::nullopt;
    }
    const auto table_rva = to_rva(image_.image_base, memory->address);
    if (!table_rva) {
        return std::nullopt;
    }
    if (const auto selector = bounded_selector(indexed, memory->index)) {
        auto count = std::uint64_t{selector->count};
        if (selector->byte_table) {
            // A dense byte table selects the DWORD entry. Its largest value bounds the jump table.
            const auto bytes = image_.bytes_at(*selector->byte_table);
            if (count > bytes.size() ||
                intersects_decoded(*selector->byte_table, static_cast<Rva>(*selector->byte_table + count))) {
                return std::nullopt;
            }
            const auto largest = std::ranges::max(bytes.first(static_cast<std::size_t>(count)));
            count = std::to_integer<std::uint64_t>(largest) + 1;
        }
        const auto data = image_.bytes_at(*table_rva);
        if (count > data.size() / sizeof(std::uint32_t) ||
            std::uint64_t{*table_rva} + count * 4 > std::numeric_limits<Rva>::max() ||
            intersects_decoded(*table_rva, static_cast<Rva>(*table_rva + count * 4))) {
            return std::nullopt;
        }
        JumpTable table{.table_rva = *table_rva, .byte_table = selector->byte_table,
                        .byte_count = selector->byte_table ? selector->count : 0};
        for (std::size_t index = 0; index < count; ++index) {
            const auto target = table_target(data, index, relative_base);
            if (!target || (*target >= selector->first && *target < jump->second.end()) ||
                (*target >= *table_rva && *target < *table_rva + count * 4)) {
                return std::nullopt;
            }
            table.targets.push_back(*target);
        }
        return table;
    }
    return indexed == jump ? inferred_table(jump->first, *table_rva) : std::nullopt;
}

std::optional<Rva> Analysis::table_target(std::span<const std::byte> data, std::size_t index,
                                          std::uint32_t relative_base) const {
    std::uint32_t address{};
    static_assert(std::endian::native == std::endian::little);
    std::memcpy(&address, data.data() + 4 * index, sizeof(address));
    address += relative_base; // DWORD arithmetic matches x86 ADD for signed table displacements.
    const auto target = to_rva(image_.image_base, address);
    return target && !code_at(*target).empty() && !intersects_decoded(*target, *target) ? target : std::nullopt;
}

std::map<Rva, Instruction>::const_iterator Analysis::predecessor(
    std::map<Rva, Instruction>::const_iterator current) const {
    // The instruction must be reached only by falling through from the previous instruction.
    if (current == instructions_.begin() || branch_targets_.contains(current->first) || seeds_.contains(current->first)) {
        return instructions_.end();
    }
    const auto previous = std::prev(current);
    return previous->second.end() == current->first ? previous : instructions_.end();
}

std::optional<Selector> Analysis::bounded_selector(std::map<Rva, Instruction>::const_iterator use,
                                                   x86_reg index) const {
    // Compilers schedule unrelated instructions between CMP, the range check, the byte-table load and the jump.
    constexpr unsigned search_limit = 24;
    auto tracked = index;
    std::optional<Rva> byte_table;
    std::optional<Rva> first_guarded;
    bool inclusive = false;
    for (unsigned steps = 0; steps < search_limit; ++steps) {
        use = predecessor(use);
        if (use == instructions_.end()) {
            return std::nullopt;
        }
        const auto& instruction = use->second;
        if (instruction.flow == Flow::call) {
            constexpr std::uint8_t caller_saved = 0x07; // EAX, ECX and EDX.
            if (first_guarded || (register_bit(tracked) & caller_saved)) {
                return std::nullopt;
            }
            continue;
        }
        if (instruction.flow != Flow::next) {
            if (first_guarded || !instruction.direct ||
                (instruction.opcode != X86_INS_JA && instruction.opcode != X86_INS_JAE) ||
                code_at(*instruction.direct).empty()) {
                return std::nullopt;
            }
            first_guarded = use->first;
            inclusive = instruction.opcode == X86_INS_JA;
            continue;
        }
        if (first_guarded && instruction.bound && instruction.bound->reg == tracked) {
            const auto count = std::uint64_t{instruction.bound->bound} + inclusive;
            if (!count || count > 65536) {
                return std::nullopt;
            }
            return Selector{static_cast<std::uint32_t>(count), *first_guarded, byte_table};
        }
        if (first_guarded && instruction.writes_flags) {
            return std::nullopt;
        }
        if (!(instruction.written_registers & register_bit(tracked))) {
            continue;
        }
        if (instruction.mask_limit && !first_guarded && instruction.operand_reg == tracked) {
            return Selector{*instruction.mask_limit + 1, use->first, byte_table};
        }
        if (instruction.byte_memory && !byte_table && instruction.opcode == X86_INS_MOVZX) {
            const auto& load = *instruction.byte_memory;
            const bool by_base = load.base != X86_REG_INVALID && load.index == X86_REG_INVALID;
            const bool by_index = load.base == X86_REG_INVALID && load.index != X86_REG_INVALID && load.scale == 1;
            byte_table = by_base || by_index ? to_rva(image_.image_base, load.address) : std::nullopt;
            if (!byte_table) {
                return std::nullopt;
            }
            tracked = by_base ? load.base : load.index;
            continue;
        }
        if (instruction.opcode == X86_INS_MOV && instruction.operand_reg == tracked &&
            register_bit(instruction.source_reg)) {
            tracked = instruction.source_reg;
            continue;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<JumpTable> Analysis::inferred_table(Rva site, Rva table_rva) const {
    // MSVC stores each switch table in .text beside its function. Accept the leading run of plausible case
    // addresses when the range check is out of reach. Extra entries only add reachable instruction starts.
    constexpr Rva function_span = 64 * 1024;
    const auto data = code_at(table_rva);
    auto limit = static_cast<Rva>(std::min<std::size_t>(data.size(), 4 * 1024));
    if (const auto next = instructions_.lower_bound(table_rva); next != instructions_.end()) {
        limit = std::min(limit, next->first - table_rva);
    }
    for (const auto& [other, table] : tables_) {
        if (other != site && table.table_rva && *table.table_rva > table_rva) {
            limit = std::min(limit, *table.table_rva - table_rva);
        }
    }
    if (intersects_decoded(table_rva, table_rva)) {
        return std::nullopt;
    }
    JumpTable table{.table_rva = table_rva, .inferred = true};
    for (Rva offset = 0; offset + 4 <= limit; offset += 4) {
        const auto target = table_target(data, offset / 4, 0);
        if (!target || (*target >= table_rva && *target < table_rva + offset + 4) ||
            (*target > site ? *target - site : site - *target) > function_span) {
            break;
        }
        if (*target > table_rva) {
            limit = std::min(limit, *target - table_rva);
        }
        table.targets.push_back(*target);
    }
    return table.targets.empty() ? std::nullopt : std::optional{std::move(table)};
}

void Analysis::discover_instructions() {
    while (!work_.empty()) {
        const auto rva = work_.front();
        work_.pop_front();
        if (intersects_decoded(rva, rva)) {
            continue;
        }
        const auto decoded = decoder_.decode(rva, image_.image_base, code_at(rva));
        if (!decoded || intersects_decoded(rva, decoded->end())) {
            continue;
        }
        const auto& instruction = instructions_.emplace(rva, *decoded).first->second;
        if (instruction.direct) {
            branch_targets_.insert(*instruction.direct);
            if (instruction.flow == Flow::call) {
                seed(*instruction.direct, direct_call);
            } else {
                schedule(*instruction.direct);
            }
        }
        if (instruction.flow == Flow::next || instruction.flow == Flow::conditional ||
            (instruction.flow == Flow::call && !never_returns(instruction))) {
            schedule(instruction.end());
        }
        if (instruction.flow == Flow::jump &&
            ((instruction.memory && instruction.memory->index != X86_REG_INVALID) ||
             instruction.operand_reg != X86_REG_INVALID)) {
            indirect_jumps_.insert(rva);
        }
    }
}

void Analysis::discover() {
    do {
        discover_instructions();

        for (const auto rva : indirect_jumps_) {
            if (tables_.contains(rva)) {
                continue;
            }
            if (auto table = jump_table(instructions_.find(rva))) {
                for (const auto target : table->targets) {
                    branch_targets_.insert(target);
                    schedule(target);
                }
                tables_.emplace(rva, std::move(*table));
            }
        }
    } while (!work_.empty());
}

bool Analysis::has_frame_epilogue(Rva start, std::span<const std::byte> bytes) {
    // Look for an exit along a reachable path without following calls or scanning across .text sections.
    constexpr std::size_t byte_budget = 4096;
    constexpr std::size_t instruction_budget = 256;
    bytes = bytes.first(std::min(bytes.size(), byte_budget));
    std::set<Rva> reached{start};
    std::deque<Rva> pending{start};
    const auto decode = [&](Rva rva) -> std::optional<Instruction> {
        if (rva < start || rva - start >= bytes.size() || intersects_decoded(rva, rva)) {
            return std::nullopt;
        }
        const auto allowed = bytes.subspan(rva - start);
        if (const auto known = instructions_.find(rva); known != instructions_.end()) {
            return known->second.size <= allowed.size() ? std::optional{known->second} : std::nullopt;
        }
        auto instruction = decoder_.decode(rva, image_.image_base, allowed);
        if (instruction && intersects_decoded(rva, instruction->end())) {
            return std::nullopt;
        }
        return instruction;
    };
    const auto append = [&](Rva rva) {
        if (rva >= start && rva - start < bytes.size() && !seeds_.contains(rva) && reached.insert(rva).second) {
            pending.push_back(rva);
        }
    };
    for (std::size_t steps = 0; steps < instruction_budget && !pending.empty(); ++steps) {
        const auto rva = pending.front();
        pending.pop_front();
        const auto instruction = decode(rva);
        if (!instruction) {
            continue;
        }
        if (instruction->restores_frame && !seeds_.contains(instruction->end())) {
            const auto exit = decode(instruction->end());
            if (exit && (exit->opcode == X86_INS_RET ||
                         (exit->flow == Flow::jump && exit->direct && seeds_.contains(*exit->direct)))) {
                return true;
            }
        }
        if (instruction->flow == Flow::next || instruction->flow == Flow::call || instruction->flow == Flow::conditional) {
            append(instruction->end());
        }
        if (instruction->direct && (instruction->flow == Flow::jump || instruction->flow == Flow::conditional)) {
            append(*instruction->direct);
        }
    }
    return false;
}

void Analysis::find_prologues() {
    for (const auto* section : text_) {
        const auto bytes = section->bytes;
        for (std::size_t offset = 0; offset + 2 < bytes.size(); ++offset) {
            if (bytes[offset] != std::byte{0x55} ||
                !((bytes[offset + 1] == std::byte{0x8b} && bytes[offset + 2] == std::byte{0xec}) ||
                  (bytes[offset + 1] == std::byte{0x89} && bytes[offset + 2] == std::byte{0xe5}))) {
                continue;
            }
            const auto rva = section->rva + static_cast<Rva>(offset);
            if (intersects_decoded(rva, rva)) {
                continue;
            }
            if (in_jump_table(rva)) {
                continue;
            }
            if (seeds_.contains(rva)) {
                seed(rva, prologue);
            } else if ((!instructions_.contains(rva) || branch_targets_.contains(rva)) &&
                       has_frame_epilogue(rva, bytes.subspan(offset))) {
                seed(rva, prologue);
                // Record the accepted routine's instruction spans before examining later byte signatures.
                discover_instructions();
            }
        }
    }
}

bool Analysis::in_jump_table(Rva rva) const {
    return std::ranges::any_of(tables_, [rva](const auto& entry) {
        const auto& table = entry.second;
        return (!table.overridden && table.table_rva && rva >= *table.table_rva &&
                rva - *table.table_rva < table.targets.size() * 4) ||
               (table.byte_table && rva >= *table.byte_table && rva - *table.byte_table < table.byte_count);
    });
}

bool Analysis::never_returns(const Instruction& call) {
    // Compilers place data or another function after these calls.
    const auto import_slot = [&](const Instruction& instruction) -> std::optional<Rva> {
        const auto& memory = instruction.memory;
        return memory && memory->base == X86_REG_INVALID && memory->index == X86_REG_INVALID
            ? to_rva(image_.image_base, memory->address) : std::nullopt;
    };
    auto slot = import_slot(call);
    if (call.direct && !code_at(*call.direct).empty()) {
        const auto target = decoder_.decode(*call.direct, image_.image_base, code_at(*call.direct));
        if (target && target->flow == Flow::jump) {
            slot = import_slot(*target);
        }
    }
    return slot && no_return_slots_.contains(*slot);
}

bool Analysis::plausible_entry(Rva start) {
    // Follow every local path from the candidate. Real functions decode cleanly to a return, a tail jump or
    // known code. Data soon reaches an invalid, privileged or overlapping instruction.
    constexpr std::size_t instruction_budget = 512;
    std::map<Rva, Rva> reached;
    std::deque<Rva> pending{start};
    bool exits = false;
    while (!pending.empty() && reached.size() < instruction_budget) {
        const auto rva = pending.front();
        pending.pop_front();
        if (reached.contains(rva) || instructions_.contains(rva)) {
            exits |= instructions_.contains(rva);
            continue;
        }
        const auto code = code_at(rva);
        const auto instruction = code.empty() || in_jump_table(rva)
            ? std::nullopt : decoder_.decode(rva, image_.image_base, code);
        if (!instruction || instruction->unlikely || intersects_decoded(rva, instruction->end())) {
            return false;
        }
        const auto next = reached.lower_bound(rva);
        if ((next != reached.end() && next->first < instruction->end()) ||
            (next != reached.begin() && std::prev(next)->second > rva)) {
            return false;
        }
        reached.emplace(rva, instruction->end());
        if (instruction->direct) {
            if (code_at(*instruction->direct).empty() || intersects_decoded(*instruction->direct, *instruction->direct)) {
                return false;
            }
            if (instruction->flow != Flow::call) {
                pending.push_back(*instruction->direct);
            }
        }
        if (instruction->flow == Flow::next || instruction->flow == Flow::conditional ||
            (instruction->flow == Flow::call && !never_returns(*instruction))) {
            pending.push_back(instruction->end());
        } else {
            exits = true;
        }
    }
    return exits || !pending.empty();
}

bool Analysis::follows_boundary(Rva rva) const {
    // A function starts after a return, a jump, a switch table, padding or a compiler filler.
    if (rva && in_jump_table(rva - 1)) {
        return true;
    }
    const auto next = instructions_.lower_bound(rva);
    if (next != instructions_.begin()) {
        const auto& previous = std::prev(next)->second;
        if (previous.end() == rva) {
            return previous.flow == Flow::stop || previous.flow == Flow::jump;
        }
    }
    const auto ends_with = [&](std::initializer_list<unsigned char> bytes) {
        const auto size = static_cast<Rva>(bytes.size());
        const auto code = rva >= size ? code_at(rva - size) : std::span<const std::byte>{};
        return code.size() > size && std::ranges::equal(bytes, code.first(size), {}, {},
                                                        [](std::byte value) { return std::to_integer<unsigned char>(value); });
    };
    return ends_with({0xcc}) || ends_with({0x90}) || ends_with({0xc3}) || ends_with({0x8b, 0xff}) ||
           ends_with({0x8d, 0x49, 0x00}) || ends_with({0x8d, 0x64, 0x24, 0x00}) ||
           ends_with({0x8d, 0xa4, 0x24, 0x00, 0x00, 0x00, 0x00});
}

bool Analysis::add_pointer_target(Rva rva, Origin origin, bool accept_alignment) {
    if (code_at(rva).empty() || rejected_pointers_.contains(rva)) {
        return false;
    }
    if (const auto known = seeds_.find(rva); known != seeds_.end()) {
        known->second.origins |= origin;
        return false;
    }
    // Exception continuations can name any decoded label through an immediate. Other values need a boundary,
    // because packed data and text often fall inside the .text address range.
    if (!(origin == code_pointer && instructions_.contains(rva)) && !follows_boundary(rva) &&
        !(accept_alignment && rva % 16 == 0 && !instructions_.contains(rva))) {
        return false;
    }
    if (intersects_decoded(rva, rva) || in_jump_table(rva) ||
        (!instructions_.contains(rva) && !plausible_entry(rva))) {
        rejected_pointers_.insert(rva);
        return false;
    }
    seed(rva, origin);
    discover();
    return true;
}

bool Analysis::find_code_pointers(bool accept_alignment) {
    // Callback arguments, exception handlers and vtable-free function pointers appear as immediates.
    std::set<Rva> candidates;
    for (const auto& [rva, instruction] : instructions_) {
        if (instruction.direct) {
            continue;
        }
        for (std::uint8_t index = 0; index < instruction.constant_count; ++index) {
            if (const auto target = to_rva(image_.image_base, instruction.constants[index]);
                target && !code_at(*target).empty()) {
                candidates.insert(*target);
            }
        }
    }
    bool changed = false;
    for (const auto target : candidates) {
        changed |= add_pointer_target(target, code_pointer, accept_alignment);
    }
    return changed;
}

bool Analysis::find_data_pointers(bool accept_alignment) {
    // Virtual tables, initializer lists and exception unwind maps hold aligned absolute addresses.
    bool changed = false;
    for (const auto& section : image_.sections) {
        if (section.executable || section.name == ".rsrc" || section.name == ".reloc") {
            continue;
        }
        for (std::size_t offset = (4 - section.rva % 4) % 4; offset + 4 <= section.bytes.size(); offset += 4) {
            if (in_jump_table(section.rva + static_cast<Rva>(offset))) {
                continue;
            }
            std::uint32_t address{};
            std::memcpy(&address, section.bytes.data() + offset, sizeof(address));
            if (const auto target = to_rva(image_.image_base, address)) {
                changed |= add_pointer_target(*target, data_pointer, accept_alignment);
            }
        }
    }
    return changed;
}

std::vector<Rva> Analysis::successors(const Instruction& instruction) const {
    std::vector<Rva> result;
    const auto append = [&](Rva target) {
        if (instructions_.contains(target)) {
            result.push_back(target);
        }
    };
    if (instruction.flow == Flow::next || instruction.flow == Flow::call || instruction.flow == Flow::conditional) {
        append(instruction.end());
    }
    if (instruction.direct && (instruction.flow == Flow::jump || instruction.flow == Flow::conditional)) {
        append(*instruction.direct);
    }
    if (const auto table = tables_.find(instruction.rva); table != tables_.end()) {
        for (const auto target : table->second.targets) {
            append(target);
        }
    }
    std::ranges::sort(result);
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

Json Analysis::make_cfg() const {
    std::set<Rva> leaders;
    for (const auto& [rva, function] : seeds_) {
        if (instructions_.contains(rva)) {
            leaders.insert(rva);
        }
    }
    for (const auto& [rva, instruction] : instructions_) {
        if (instruction.flow == Flow::jump || instruction.flow == Flow::conditional) {
            const auto destinations = successors(instruction);
            leaders.insert(destinations.begin(), destinations.end());
        }
    }

    struct Block {
        std::vector<Rva> instructions;
        Rva end{};
        std::vector<Rva> successors;
    };
    std::map<Rva, Block> blocks;
    for (const auto leader : leaders) {
        auto& block = blocks[leader];
        auto iterator = instructions_.find(leader);
        for (;;) {
            const auto& instruction = iterator->second;
            block.instructions.push_back(instruction.rva);
            block.end = instruction.end();
            const auto next = std::next(iterator);
            if ((instruction.flow != Flow::next && instruction.flow != Flow::call) ||
                next == instructions_.end() || next->first != block.end || leaders.contains(next->first)) {
                block.successors = successors(instruction);
                break;
            }
            iterator = next;
        }
    }

    auto functions = Json::array();
    std::set<Rva> claimed_blocks;
    for (const auto& [rva, info] : seeds_) {
        if (!blocks.contains(rva)) {
            continue;
        }
        auto origins = Json::array();
        if (info.origins & entry) { origins.push_back("entry"); }
        if (info.origins & exported) { origins.push_back("export"); }
        if (info.origins & direct_call) { origins.push_back("direct_call"); }
        if (info.origins & prologue) { origins.push_back("prologue"); }
        if (info.origins & configured) { origins.push_back("configured"); }
        if (info.origins & code_pointer) { origins.push_back("code_pointer"); }
        if (info.origins & data_pointer) { origins.push_back("data_pointer"); }

        std::set<Rva> seen{rva};
        std::deque<Rva> queue{rva};
        while (!queue.empty()) {
            const auto address = queue.front();
            queue.pop_front();
            for (const auto successor : blocks.at(address).successors) {
                if (blocks.contains(successor) && !seeds_.contains(successor) && seen.insert(successor).second) {
                    queue.push_back(successor);
                }
            }
        }
        auto owned = Json::array();
        for (const auto address : seen) {
            const auto& block = blocks.at(address);
            claimed_blocks.insert(address);
            owned.push_back({{"rva", address}, {"end_rva", block.end}, {"instruction_rvas", block.instructions},
                             {"successors", block.successors}});
        }
        functions.push_back({{"rva", rva}, {"origins", std::move(origins)}, {"exports", info.exports},
                             {"blocks", std::move(owned)}});
    }

    std::map<Rva, const Pe32AnalysisImport*> imports;
    for (const auto& entry : image_.imports) {
        imports[entry.iat_rva] = &entry;
    }
    auto external_calls = Json::array();
    auto local_calls = Json::array();
    auto unresolved = Json::array();
    for (const auto& [rva, instruction] : instructions_) {
        if (instruction.flow == Flow::call && instruction.direct) {
            local_calls.push_back({{"site_rva", rva}, {"target_rva", *instruction.direct}});
        }
        if (instruction.flow != Flow::call && instruction.flow != Flow::jump) {
            continue;
        }
        if (instruction.memory && instruction.memory->base == X86_REG_INVALID &&
            instruction.memory->index == X86_REG_INVALID) {
            const auto slot = to_rva(image_.image_base, instruction.memory->address);
            if (const auto found = slot ? imports.find(*slot) : imports.end(); found != imports.end()) {
                external_calls.push_back({{"site_rva", rva}, {"iat_rva", *slot}, {"module", found->second->module},
                                          {"symbol", found->second->symbol},
                                          {"kind", instruction.flow == Flow::call ? "call" : "jump"}});
                continue;
            }
        }
        if (!instruction.direct && !tables_.contains(rva)) {
            unresolved.push_back({{"site_rva", rva}, {"kind", instruction.flow == Flow::call ? "call" : "jump"}});
        }
    }

    auto tables = Json::array();
    for (const auto& [site, table] : tables_) {
        Json description{{"site_rva", site}, {"table_rva", table.table_rva ? Json(*table.table_rva) : Json(nullptr)},
                         {"targets", table.targets}};
        if (table.overridden) {
            description["overridden"] = true;
        }
        if (table.byte_table) {
            description["byte_table"] = {{"rva", *table.byte_table}, {"size", table.byte_count}};
        }
        if (table.inferred) {
            description["inferred"] = true;
        }
        tables.push_back(std::move(description));
    }

    // Use the union of owned blocks so a shared tail is counted once and provisional decoding
    // outside the final function graph does not claim code. These ranges can also contain data.
    auto unclaimed_text = Json::array();
    for (const auto* section : text_) {
        auto cursor = section->rva;
        const auto end = section->rva + static_cast<Rva>(section->bytes.size());
        auto next = claimed_blocks.lower_bound(cursor);
        if (next != claimed_blocks.begin() && blocks.at(*std::prev(next)).end > cursor) {
            --next;
        }
        for (; next != claimed_blocks.end() && *next < end; ++next) {
            if (*next > cursor) {
                unclaimed_text.push_back({{"rva", cursor}, {"end_rva", *next}});
            }
            cursor = std::max(cursor, std::min(end, blocks.at(*next).end));
        }
        if (cursor < end) {
            unclaimed_text.push_back({{"rva", cursor}, {"end_rva", end}});
        }
    }

    return {{"image_base", image_.image_base}, {"entry_rva", image_.entry_rva}, {"functions", std::move(functions)},
            {"jump_tables", std::move(tables)}, {"direct_calls", std::move(local_calls)},
            {"external_iat_calls", std::move(external_calls)}, {"unresolved_indirect", std::move(unresolved)},
            {"unclaimed_text_ranges", std::move(unclaimed_text)}};
}

Json Analysis::run(std::span<const Rva> extra_roots) {
    if (image_.entry_rva) {
        seed(image_.entry_rva, entry);
    }
    for (const auto& exported_symbol : image_.exports) {
        seed(exported_symbol.rva, exported, exported_symbol.name);
    }
    for (const auto rva : extra_roots) {
        seed(rva, configured);
    }
    discover();
    find_prologues();
    discover();
    // Alignment alone is weaker evidence than a boundary. Use it once the firmer candidates are exhausted.
    for (bool accept_alignment = false, changed = true; changed || !accept_alignment;) {
        accept_alignment = !changed;
        changed = find_code_pointers(accept_alignment) | find_data_pointers(accept_alignment);
    }
    for (const auto& [site, targets] : jump_overrides_) {
        schedule(site);
    }
    discover();
    for (const auto& [site, targets] : jump_overrides_) {
        if (!tables_.contains(site)) {
            throw std::invalid_argument(std::format("Jump-table override site RVA 0x{:08x} is not an instruction boundary", site));
        }
        for (const auto target : targets) {
            if (!instructions_.contains(target)) {
                throw std::invalid_argument(std::format("Jump-table override target RVA 0x{:08x} is not an instruction boundary",
                                                        target));
            }
        }
    }
    // Later discoveries can bypass an earlier guard or invalidate a claimed case boundary.
    std::erase_if(tables_, [&](const auto& entry) {
        return !entry.second.overridden &&
               (!jump_table(instructions_.find(entry.first)) ||
                !std::ranges::all_of(entry.second.targets, [&](Rva target) { return instructions_.contains(target); }));
    });
    return make_cfg();
}

} // namespace

Json analyze_pe32(const Pe32AnalysisImage& image, std::span<const std::uint32_t> extra_roots,
                  std::span<const Pe32JumpTableOverride> jump_overrides) {
    return Analysis(image, jump_overrides).run(extra_roots);
}

} // namespace pirates
