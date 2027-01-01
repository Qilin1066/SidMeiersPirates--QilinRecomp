#include "x86_lifter.hpp"

#include <capstone/capstone.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using Rva = std::uint32_t;
using Json = nlohmann::json;
using FunctionAbi = std::map<Rva, x86::CallSignature>;

struct Block {
    Rva end;
    std::vector<Rva> instructions;
    std::vector<Rva> successors;

    bool operator==(const Block&) const = default;
};

struct ReturnAbi {
    const x86::CallSignature* signature{};
    bool use_raw_return{};
    bool conflicting{};
};

Rva rva_field(const Json& field) {
    if (!field.is_number_unsigned() || field.get<std::uint64_t>() > std::numeric_limits<Rva>::max()) {
        throw std::runtime_error("Invalid 32-bit RVA in CFG");
    }
    return field.get<Rva>();
}

std::vector<Rva> rva_list(const Json& list) {
    if (!list.is_array()) {
        throw std::runtime_error("Expected an RVA array in CFG");
    }
    std::vector<Rva> result;
    result.reserve(list.size());
    for (const auto& field : list) {
        result.push_back(rva_field(field));
    }
    return result;
}

std::string hex(std::uint32_t value) {
    return std::format("0x{:08x}u", value);
}

std::string emit_signature(x86::CallSignature signature) {
    const auto name = [&]() -> std::string_view {
        switch (signature.convention) {
        case x86::CallConvention::cdecl_call: return "cdecl_call";
        case x86::CallConvention::stdcall_call: return "stdcall_call";
        case x86::CallConvention::fastcall_call: return "fastcall_call";
        case x86::CallConvention::thiscall_call: return "thiscall_call";
        }
        throw std::invalid_argument("Invalid x86 calling convention");
    }();
    return std::format("x86::CallSignature{{x86::CallConvention::{}, {}u}}", name, signature.argument_words);
}

std::string mangle(std::string_view kind, Rva rva) {
    // Fixed roles and canonical RVAs keep guest names out of C++ identifiers.
    return std::format("xrc_{}_{:08x}", kind, rva);
}

constexpr std::size_t instructions_per_helper = 256;
constexpr std::size_t instructions_per_shard = 2048;
constexpr std::size_t helpers_per_shard = 128;
constexpr std::size_t route_fanout = 32;

constexpr std::string_view generated_runtime_include = "#include \"x86_lift_runtime.hpp\"\n";
constexpr std::string_view generated_source_begin =
    "#include \"lift_warnings_begin.hpp\"\n\nnamespace pirates::lifted {\n\nusing x86::GuestContext;\n\n";
constexpr std::string_view generated_source_end =
    "} // namespace pirates::lifted\n\n#include \"lift_warnings_end.hpp\"\n";

void emit_shard_includes(std::ostream& output, std::string_view body) {
    output << generated_runtime_include;
    // Match only generated calls. Replacement snippets have their own translation unit.
    if (body.contains("x86::call_abi(") || body.contains("x86::ret_abi(")) {
        output << "#include \"x86_call_abi.hpp\"\n";
    }
    if (body.contains("x86::x87_")) {
        output << "#include \"x86_x87.hpp\"\n";
    }
}

std::string body_include(const std::filesystem::path& body) {
    const auto generic = body.generic_u8string();
    const std::string path(generic.begin(), generic.end());
    if (path.find_first_of("\"\r\n") != std::string::npos || !body.is_absolute()) {
        throw std::invalid_argument("Replacement body must have an absolute path representable as a C++ include");
    }
    return std::format("#include \"{}\"\n", path);
}

class Decoder {
public:
    Decoder() {
        if (cs_open(CS_ARCH_X86, CS_MODE_32, &handle_) != CS_ERR_OK) {
            throw std::runtime_error("Could not initialize the Capstone x86 decoder");
        }
        if (cs_option(handle_, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK || !(instruction_ = cs_malloc(handle_))) {
            cs_close(&handle_);
            throw std::runtime_error("Could not allocate Capstone instruction detail");
        }
    }

    ~Decoder() {
        cs_free(instruction_, 1);
        cs_close(&handle_);
    }

    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    const cs_insn& decode(std::span<const std::byte> bytes, std::uint32_t va, Rva rva) {
        auto address = static_cast<std::uint64_t>(va);
        const auto* code = reinterpret_cast<const std::uint8_t*>(bytes.data());
        auto size = bytes.size();
        if (bytes.empty() || !cs_disasm_iter(handle_, &code, &size, &address, instruction_)) {
            throw std::runtime_error(std::format("Cannot decode x86 instruction at RVA 0x{:08x}", rva));
        }
        return *instruction_;
    }

private:
    csh handle_{};
    cs_insn* instruction_{};
};

struct RegisterFamily {
    x86_reg dword;
    x86_reg word;
    x86_reg low;
    x86_reg high;
    std::string_view name;
};

constexpr std::array register_families{
    RegisterFamily{X86_REG_EAX, X86_REG_AX, X86_REG_AL, X86_REG_AH, "eax"},
    RegisterFamily{X86_REG_ECX, X86_REG_CX, X86_REG_CL, X86_REG_CH, "ecx"},
    RegisterFamily{X86_REG_EDX, X86_REG_DX, X86_REG_DL, X86_REG_DH, "edx"},
    RegisterFamily{X86_REG_EBX, X86_REG_BX, X86_REG_BL, X86_REG_BH, "ebx"},
    RegisterFamily{X86_REG_ESP, X86_REG_SP, X86_REG_INVALID, X86_REG_INVALID, "esp"},
    RegisterFamily{X86_REG_EBP, X86_REG_BP, X86_REG_INVALID, X86_REG_INVALID, "ebp"},
    RegisterFamily{X86_REG_ESI, X86_REG_SI, X86_REG_INVALID, X86_REG_INVALID, "esi"},
    RegisterFamily{X86_REG_EDI, X86_REG_DI, X86_REG_INVALID, X86_REG_INVALID, "edi"},
};

[[noreturn]] void unsupported(Rva rva, const cs_insn& insn, std::string_view reason) {
    throw std::runtime_error(std::format("Cannot lift RVA 0x{:08x}: {} {} ({})",
                                         rva, insn.mnemonic, insn.op_str, reason));
}

std::string_view address_register(x86_reg reg, Rva rva, const cs_insn& insn) {
    if (reg == X86_REG_INVALID) {
        return "none";
    }
    for (const auto& family : register_families) {
        if (reg == family.dword) {
            return family.name;
        }
    }
    unsupported(rva, insn, "unsupported effective-address register");
}

std::string operand(const cs_x86_op& op, Rva rva, const cs_insn& insn, bool allow_wide_memory = false) {
    if (op.size != 1 && op.size != 2 && op.size != 4 &&
        !(allow_wide_memory && op.type == X86_OP_MEM && (op.size == 8 || op.size == 10))) {
        unsupported(rva, insn, "unsupported operand width");
    }
    switch (op.type) {
    case X86_OP_REG: {
        if (op.reg != X86_REG_INVALID) {
            for (const auto& family : register_families) {
                if ((op.size == 4 && op.reg == family.dword) || (op.size == 2 && op.reg == family.word) ||
                    (op.size == 1 && op.reg == family.low)) {
                    return std::format("Operand::reg(Reg::{}, {})", family.name, op.size);
                }
                if (op.size == 1 && op.reg == family.high) {
                    return std::format("Operand::reg(Reg::{}, 1, 8)", family.name);
                }
            }
        }
        unsupported(rva, insn, "unsupported register");
    }
    case X86_OP_IMM:
        return std::format("Operand::imm({}, {})", hex(static_cast<std::uint32_t>(op.imm)), op.size);
    case X86_OP_MEM: {
        const auto& mem = op.mem;
        const bool fs = mem.segment == X86_REG_FS && insn.id != X86_INS_LEA;
        if (mem.segment != X86_REG_INVALID && mem.segment != X86_REG_DS &&
            mem.segment != X86_REG_SS && mem.segment != X86_REG_ES && mem.segment != X86_REG_FS) {
            unsupported(rva, insn, "unsupported segment override");
        }
        if (fs && op.size != 4) {
            unsupported(rva, insn, "FS exception frame operands require a DWORD access");
        }
        if (mem.scale != 1 && mem.scale != 2 && mem.scale != 4 && mem.scale != 8) {
            unsupported(rva, insn, "unsupported effective-address scale");
        }
        return std::format("Operand::mem({}, Reg::{}, Reg::{}, {}, {}{})", op.size,
                           address_register(mem.base, rva, insn), address_register(mem.index, rva, insn),
                           mem.scale, hex(static_cast<std::uint32_t>(mem.disp)), fs ? ", x86::Segment::fs" : "");
    }
    default:
        unsupported(rva, insn, "unsupported operand");
    }
}

std::string x87_operand(const cs_x86_op& op, Rva rva, const cs_insn& insn, bool allow_memory) {
    if (op.type == X86_OP_REG && op.reg >= X86_REG_ST0 && op.reg <= X86_REG_ST7) {
        return std::format("{}u", static_cast<unsigned>(op.reg - X86_REG_ST0));
    }
    if (allow_memory && op.type == X86_OP_MEM &&
        (op.size == 4 || op.size == 8 || (op.size == 10 && insn.id == X86_INS_FLD))) {
        return operand(op, rva, insn, true);
    }
    unsupported(rva, insn, "expected a supported x87 register or real memory operand");
}

std::string_view binary_alu(unsigned opcode) {
    switch (opcode) {
    case X86_INS_ADD: return "Add";
    case X86_INS_ADC: return "Adc";
    case X86_INS_SUB: return "Sub";
    case X86_INS_SBB: return "Sbb";
    case X86_INS_CMP: return "Cmp";
    case X86_INS_TEST: return "Test";
    case X86_INS_AND: return "And";
    case X86_INS_OR: return "Or";
    case X86_INS_XOR: return "Xor";
    case X86_INS_SHL:
    case X86_INS_SAL: return "Shl";
    case X86_INS_SHR: return "Shr";
    case X86_INS_SAR: return "Sar";
    case X86_INS_ROL: return "Rol";
    case X86_INS_ROR: return "Ror";
    case X86_INS_RCL: return "Rcl";
    case X86_INS_RCR: return "Rcr";
    default: return {};
    }
}

std::string_view unary_alu(unsigned opcode) {
    switch (opcode) {
    case X86_INS_INC: return "Inc";
    case X86_INS_DEC: return "Dec";
    case X86_INS_NEG: return "Neg";
    case X86_INS_NOT: return "Not";
    default: return {};
    }
}

struct PredicateOpcodes {
    std::string_view name;
    unsigned branch;
    unsigned move;
    unsigned set;
};

constexpr std::array predicate_opcodes{
    PredicateOpcodes{"O", X86_INS_JO, X86_INS_CMOVO, X86_INS_SETO},
    PredicateOpcodes{"No", X86_INS_JNO, X86_INS_CMOVNO, X86_INS_SETNO},
    PredicateOpcodes{"B", X86_INS_JB, X86_INS_CMOVB, X86_INS_SETB},
    PredicateOpcodes{"Ae", X86_INS_JAE, X86_INS_CMOVAE, X86_INS_SETAE},
    PredicateOpcodes{"E", X86_INS_JE, X86_INS_CMOVE, X86_INS_SETE},
    PredicateOpcodes{"Ne", X86_INS_JNE, X86_INS_CMOVNE, X86_INS_SETNE},
    PredicateOpcodes{"Be", X86_INS_JBE, X86_INS_CMOVBE, X86_INS_SETBE},
    PredicateOpcodes{"A", X86_INS_JA, X86_INS_CMOVA, X86_INS_SETA},
    PredicateOpcodes{"S", X86_INS_JS, X86_INS_CMOVS, X86_INS_SETS},
    PredicateOpcodes{"Ns", X86_INS_JNS, X86_INS_CMOVNS, X86_INS_SETNS},
    PredicateOpcodes{"P", X86_INS_JP, X86_INS_CMOVP, X86_INS_SETP},
    PredicateOpcodes{"Np", X86_INS_JNP, X86_INS_CMOVNP, X86_INS_SETNP},
    PredicateOpcodes{"L", X86_INS_JL, X86_INS_CMOVL, X86_INS_SETL},
    PredicateOpcodes{"Ge", X86_INS_JGE, X86_INS_CMOVGE, X86_INS_SETGE},
    PredicateOpcodes{"Le", X86_INS_JLE, X86_INS_CMOVLE, X86_INS_SETLE},
    PredicateOpcodes{"G", X86_INS_JG, X86_INS_CMOVG, X86_INS_SETG},
};

constexpr auto predicate_by_opcode = [] {
    std::array<const PredicateOpcodes*, X86_INS_ENDING> table{};
    for (const auto& predicate : predicate_opcodes) {
        table[predicate.branch] = &predicate;
        table[predicate.move] = &predicate;
        table[predicate.set] = &predicate;
    }
    return table;
}();

bool emit_instruction(std::ostream& output, Rva rva, const cs_insn& insn, std::uint32_t next_va,
                      const x86::CallSignature* callee, ReturnAbi return_abi) {
    const auto& x86 = insn.detail->x86;
    if (x86.prefix[0]) {
        unsupported(rva, insn, "unsupported lock or repeat prefix");
    }
    if (x86.addr_size != 4 && insn.id != X86_INS_JCXZ) {
        unsupported(rva, insn, "unsupported address size");
    }

    auto require = [&](unsigned count) {
        if (x86.op_count != count) {
            unsupported(rva, insn, "unexpected operand count");
        }
    };
    auto op = [&](unsigned index) {
        return operand(x86.operands[index], rva, insn);
    };
    auto direct_target = [&] {
        require(1);
        if (x86.operands[0].type != X86_OP_IMM) {
            unsupported(rva, insn, "expected a direct branch target");
        }
        return hex(static_cast<std::uint32_t>(x86.operands[0].imm));
    };
    auto require_near32 = [&] {
        if (x86.prefix[2] == X86_PREFIX_OPSIZE) {
            unsupported(rva, insn, "16-bit near control transfers are outside the lift subset");
        }
    };

    if (const auto operation = binary_alu(insn.id); !operation.empty()) {
        require(2);
        output << std::format("    alu(ctx, Alu::{}, {}, {});\n", operation, op(0), op(1));
        return false;
    }
    if (const auto operation = unary_alu(insn.id); !operation.empty()) {
        require(1);
        output << std::format("    alu(ctx, Alu::{}, {});\n", operation, op(0));
        return false;
    }
    const auto emit_conditional_branch = [&](std::string_view predicate) {
        require_near32();
        output << std::format("    ctx.last_control_pc = ctx.eip;\n"
                              "    ctx.eip = condition(ctx, Condition::{}) ? {} : {};\n",
                              predicate, direct_target(), hex(next_va));
    };
    if (insn.id < predicate_by_opcode.size()) {
        const auto* predicate = predicate_by_opcode[insn.id];
        if (predicate && insn.id == predicate->branch) {
            emit_conditional_branch(predicate->name);
            return true;
        }
        if (predicate && insn.id == predicate->move) {
            require(2);
            output << std::format("    conditional_move(ctx, Condition::{}, {}, {});\n",
                                  predicate->name, op(0), op(1));
            return false;
        }
        if (predicate) {
            require(1);
            output << std::format("    set_condition(ctx, Condition::{}, {});\n", predicate->name, op(0));
            return false;
        }
    }

    switch (insn.id) {
    case X86_INS_JCXZ:
    case X86_INS_JECXZ:
        emit_conditional_branch(insn.id == X86_INS_JCXZ ? "Cxz" : "Ecxz");
        return true;
    case X86_INS_NOP:
        return false;
    case X86_INS_UD2:
        require(0);
        output << "    x86::raise_illegal_instruction();\n";
        return true;
    case X86_INS_SAHF:
        require(0);
        output << "    x86::sahf(ctx);\n";
        return false;
    case X86_INS_MOV:
        require(2);
        output << std::format("    mov(ctx, {}, {});\n", op(0), op(1));
        return false;
    case X86_INS_MOVSX:
    case X86_INS_MOVZX:
        require(2);
        output << std::format("    mov_extend(ctx, {}, {}, {});\n", op(0), op(1),
                              insn.id == X86_INS_MOVSX ? "true" : "false");
        return false;
    case X86_INS_LEA:
        require(2);
        output << std::format("    lea(ctx, {}, {});\n", op(0), op(1));
        return false;
    case X86_INS_IMUL:
        if (x86.op_count == 2) {
            output << std::format("    imul(ctx, {}, {}, {});\n", op(0), op(0), op(1));
        } else {
            require(3);
            output << std::format("    imul(ctx, {}, {}, {});\n", op(0), op(1), op(2));
        }
        return false;
    case X86_INS_FLD1:
    case X86_INS_FLDZ:
    case X86_INS_FRNDINT: {
        require(0);
        const auto helper = insn.id == X86_INS_FLD1 ? "fld1" : insn.id == X86_INS_FLDZ ? "fldz" : "frndint";
        output << std::format("    x86::x87_{}(ctx);\n", helper);
        return false;
    }
    case X86_INS_WAIT:
        require(0);
        output << "    x86::x87_wait(ctx);\n";
        return false;
    case X86_INS_FCOM:
    case X86_INS_FCOMP:
    case X86_INS_FUCOM: {
        const auto helper = insn.id == X86_INS_FCOM ? "fcom" : insn.id == X86_INS_FCOMP ? "fcomp" : "fucom";
        if (x86.op_count == 0) {
            output << std::format("    x86::x87_{}(ctx, 1u);\n", helper);
        } else {
            require(1);
            output << std::format("    x86::x87_{}(ctx, {});\n", helper,
                                  x87_operand(x86.operands[0], rva, insn, insn.id != X86_INS_FUCOM));
        }
        return false;
    }
    case X86_INS_FLD:
    case X86_INS_FSTP: {
        require(1);
        const auto helper = insn.id == X86_INS_FLD ? "fld" : "fstp";
        output << std::format("    x86::x87_{}(ctx, {});\n", helper,
                              x87_operand(x86.operands[0], rva, insn, insn.id == X86_INS_FLD));
        return false;
    }
    case X86_INS_FNSTSW:
    case X86_INS_FLDCW:
        require(1);
        output << std::format("    x86::x87_{}(ctx, {});\n",
                              insn.id == X86_INS_FNSTSW ? "fnstsw" : "fldcw", op(0));
        return false;
    case X86_INS_FADD:
        if (x86.op_count == 1 && x86.operands[0].type == X86_OP_REG) {
            output << std::format("    x86::x87_fadd(ctx, 0u, {});\n",
                                  x87_operand(x86.operands[0], rva, insn, false));
        } else {
            require(2);
            output << std::format("    x86::x87_fadd(ctx, {}, {});\n",
                                  x87_operand(x86.operands[0], rva, insn, false),
                                  x87_operand(x86.operands[1], rva, insn, false));
        }
        return false;
    case X86_INS_PUSH:
        require(1);
        output << std::format("    push(ctx, {});\n", op(0));
        return false;
    case X86_INS_POP:
        require(1);
        output << std::format("    pop(ctx, {});\n", op(0));
        return false;
    case X86_INS_LEAVE:
        require(0);
        output << std::format("    leave(ctx, {});\n",
                              x86.prefix[2] == X86_PREFIX_OPSIZE ? 2 : 4);
        return false;
    case X86_INS_JMP:
        require_near32();
        require(1);
        if (x86.operands[0].type == X86_OP_IMM) {
            output << std::format("    ctx.last_control_pc = ctx.eip;\n    ctx.eip = {};\n", direct_target());
        } else {
            output << std::format("    const auto target = read(ctx, {});\n"
                                  "    ctx.last_control_pc = ctx.eip;\n    ctx.eip = target;\n", op(0));
        }
        return true;
    case X86_INS_CALL:
        require_near32();
        require(1);
        if (callee) {
            output << std::format("    x86::call_abi(ctx, {}, {}, {});\n", op(0), hex(next_va),
                                  emit_signature(*callee));
        } else {
            output << std::format("    call(ctx, {}, {});\n", op(0), hex(next_va));
        }
        return true;
    case X86_INS_RET: {
        require_near32();
        std::uint16_t discard = 0;
        if (x86.op_count != 0) {
            require(1);
            if (x86.operands[0].type != X86_OP_IMM || x86.operands[0].imm < 0 ||
                x86.operands[0].imm > std::numeric_limits<std::uint16_t>::max()) {
                unsupported(rva, insn, "expected a 16-bit stack cleanup count");
            }
            discard = static_cast<std::uint16_t>(x86.operands[0].imm);
        }
        if (return_abi.conflicting) {
            unsupported(rva, insn, "shared return block has incompatible calling conventions");
        }
        if (return_abi.signature) {
            const auto expected = x86::callee_pop_bytes(*return_abi.signature);
            if (discard != expected) {
                unsupported(rva, insn, std::format("ABI requires {} stack cleanup bytes, instruction discards {}",
                                                  expected, discard));
            }
        }
        if (return_abi.signature && !return_abi.use_raw_return) {
            output << std::format("    x86::ret_abi(ctx, {}u, {});\n", discard, emit_signature(*return_abi.signature));
        } else if (discard || x86.op_count != 0) {
            output << std::format("    ret(ctx, {}u);\n", discard);
        } else {
            output << "    ret(ctx);\n";
        }
        return true;
    }
    default:
        unsupported(rva, insn, "opcode is outside the lift subset");
    }
}

class Lifter {
public:
    Lifter(const Pe32AnalysisImage& image, const Json& cfg);

    void run(std::ostream& output, std::optional<Rva> root);
    std::vector<LiftShard> run_sharded(std::optional<Rva> root, std::size_t blocks_per_shard,
                                      std::span<const LiftOverride> overrides, std::span<const LiftFunctionAbi> abi,
                                      std::span<const Rva> startup_entries);

private:
    using Overrides = std::map<Rva, LiftOverride>;

    std::uint32_t virtual_address(Rva rva) const;
    std::set<Rva> select(std::optional<Rva> root, const Overrides& overrides = {}) const;
    std::map<Rva, ReturnAbi> block_return_abis(const FunctionAbi& abi, const Overrides& overrides) const;
    const Pe32AnalysisSection& code_section(Rva start, Rva end) const;
    bool ends_with_direct_jump(const Block& block, Rva target);
    void emit_block(Rva start, const Block& block, std::string_view linkage, const FunctionAbi& abi,
                    ReturnAbi return_abi, bool guard_code_writes, const auto& append_helper,
                    bool tail_entry = false, std::optional<Rva> tail_target = {});
    void emit_jump_override(std::ostream& output, Rva rva, const cs_insn& instruction, const Block& block,
                            std::span<const Rva> targets) const;
    void emit_dispatch(std::ostream& output, std::string_view name, const auto& dispatch, bool inline_definition) const;

    const Pe32AnalysisImage& image_;
    Decoder decoder_;
    std::map<Rva, Block> blocks_;
    std::map<Rva, Rva> calls_;
    std::map<Rva, std::vector<Rva>> functions_;
    std::map<Rva, std::vector<Rva>> jump_overrides_;
};

Lifter::Lifter(const Pe32AnalysisImage& image, const Json& cfg) : image_(image) {
    if (rva_field(cfg.at("image_base")) != image_.image_base || rva_field(cfg.at("entry_rva")) != image_.entry_rva) {
        throw std::runtime_error("CFG image base or entry point does not match PE32 image");
    }

    for (const auto& function : cfg.at("functions")) {
        const auto entry = rva_field(function.at("rva"));
        const auto [function_record, inserted_function] = functions_.try_emplace(entry);
        if (!inserted_function) {
            throw std::runtime_error(std::format("Duplicate CFG function at RVA 0x{:08x}", entry));
        }
        for (const auto& block : function.at("blocks")) {
            const auto rva = rva_field(block.at("rva"));
            function_record->second.push_back(rva);
            const Block data{rva_field(block.at("end_rva")), rva_list(block.at("instruction_rvas")),
                             rva_list(block.at("successors"))};
            const auto [position, inserted] = blocks_.try_emplace(rva, data);
            if (!inserted && position->second != data) {
                throw std::runtime_error(std::format("Conflicting CFG block at RVA 0x{:08x}", rva));
            }
        }
    }

    Rva previous_end = 0;
    for (const auto& [rva, block] : blocks_) {
        if (rva < previous_end || block.end <= rva) {
            throw std::runtime_error(std::format("Invalid or overlapping CFG block at RVA 0x{:08x}", rva));
        }
        previous_end = block.end;
    }

    for (const auto& call : cfg.at("direct_calls")) {
        const auto [position, inserted] = calls_.try_emplace(rva_field(call.at("site_rva")),
                                                            rva_field(call.at("target_rva")));
        if (!inserted && position->second != rva_field(call.at("target_rva"))) {
            throw std::runtime_error("Conflicting direct call targets in CFG");
        }
    }
    if (const auto tables = cfg.find("jump_tables"); tables != cfg.end()) {
        for (const auto& table : *tables) {
            if (!table.value("overridden", false)) {
                continue;
            }
            const auto rva = rva_field(table.at("site_rva"));
            auto targets = rva_list(table.at("targets"));
            if (targets.empty() || !jump_overrides_.try_emplace(rva, std::move(targets)).second) {
                throw std::runtime_error(std::format("Empty or duplicate jump-table override at RVA 0x{:08x}", rva));
            }
        }
    }
}

std::uint32_t Lifter::virtual_address(Rva rva) const {
    const auto va = std::uint64_t{image_.image_base} + rva;
    if (va > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error(std::format("Guest virtual address overflows at RVA 0x{:08x}", rva));
    }
    return static_cast<std::uint32_t>(va);
}

std::set<Rva> Lifter::select(std::optional<Rva> root, const Overrides& overrides) const {
    std::set<Rva> selected;
    if (!root) {
        for (const auto& [rva, block] : blocks_) {
            selected.insert(rva);
        }
        return selected;
    }

    if (!functions_.contains(*root) || !blocks_.contains(*root)) {
        throw std::runtime_error(std::format("CFG has no function at RVA 0x{:08x}", *root));
    }

    std::deque<Rva> queue{*root};
    selected.insert(*root);
    auto enqueue = [&](Rva rva) {
        // Targets outside this CFG remain visible as guest addresses to the caller of step().
        if (blocks_.contains(rva) && selected.insert(rva).second) {
            queue.push_back(rva);
        }
    };
    while (!queue.empty()) {
        const auto rva = queue.front();
        queue.pop_front();
        if (overrides.contains(rva)) {
            continue;
        }
        const auto& block = blocks_.at(rva);
        for (const auto successor : block.successors) {
            enqueue(successor);
        }
        for (const auto site : block.instructions) {
            if (const auto found = calls_.find(site); found != calls_.end()) {
                enqueue(found->second);
            }
        }
    }
    return selected;
}

std::map<Rva, ReturnAbi> Lifter::block_return_abis(const FunctionAbi& abi, const Overrides& overrides) const {
    std::map<Rva, ReturnAbi> returns;
    for (const auto& [entry, signature] : abi) {
        if (overrides.contains(entry)) {
            continue;
        }
        for (const auto block : functions_.at(entry)) {
            auto& info = returns[block];
            if (info.signature && *info.signature != signature) {
                info.use_raw_return = true;
                info.conflicting |= x86::callee_pop_bytes(*info.signature) != x86::callee_pop_bytes(signature);
            }
            info.signature = &signature;
        }
    }
    if (!returns.empty()) {
        for (const auto& [entry, blocks] : functions_) {
            if (abi.contains(entry) || overrides.contains(entry)) {
                continue;
            }
            for (const auto block : blocks) {
                if (const auto info = returns.find(block); info != returns.end()) {
                    info->second.use_raw_return = true;
                }
            }
        }
    }
    return returns;
}

void Lifter::emit_jump_override(std::ostream& output, Rva rva, const cs_insn& instruction, const Block& block,
                                std::span<const Rva> targets) const {
    const auto& detail = instruction.detail->x86;
    const auto& operand = detail.operands[0];
    if (instruction.id != X86_INS_JMP || detail.op_count != 1 || detail.addr_size != 4 ||
        operand.type != X86_OP_MEM || operand.size != 4 || operand.mem.index == X86_REG_INVALID ||
        operand.mem.scale != 4 || (operand.mem.segment != X86_REG_INVALID && operand.mem.segment != X86_REG_DS)) {
        unsupported(rva, instruction, "jump-table override requires an indexed DWORD JMP");
    }
    const std::set<Rva> successors(block.successors.begin(), block.successors.end());
    for (const auto target : targets) {
        if (!successors.contains(target) || !blocks_.contains(target)) {
            throw std::runtime_error(std::format("Jump-table override at RVA 0x{:08x} has no CFG successor at 0x{:08x}",
                                                 rva, target));
        }
    }

    output << "    static constexpr std::uint32_t targets[] = {\n";
    for (std::size_t index = 0; index < targets.size(); ++index) {
        if (index % 8 == 0) {
            output << "        ";
        }
        output << hex(virtual_address(targets[index])) << ',';
        output << (index % 8 == 7 || index + 1 == targets.size() ? '\n' : ' ');
    }
    output << std::format("    }};\n    const auto index = read(ctx, Operand::reg(Reg::{}, 4));\n"
                          "    if (index >= {}u) throw std::out_of_range(\"Jump-table override at RVA 0x{:08x}: index out of range\");\n"
                          "    ctx.last_control_pc = ctx.eip;\n"
                          "    ctx.eip = targets[index];\n",
                          address_register(operand.mem.index, rva, instruction), targets.size(), rva);
}

const Pe32AnalysisSection& Lifter::code_section(Rva start, Rva end) const {
    const auto section = std::ranges::find_if(image_.sections, [&](const Pe32AnalysisSection& candidate) {
        return candidate.executable && candidate.name == ".text" && start >= candidate.rva &&
               end - candidate.rva <= candidate.bytes.size();
    });
    if (section == image_.sections.end()) {
        throw std::runtime_error(std::format("CFG block at RVA 0x{:08x} lies outside executable .text", start));
    }

    return *section;
}

bool Lifter::ends_with_direct_jump(const Block& block, Rva target) {
    if (block.instructions.empty() || block.instructions.back() >= block.end) {
        return false;
    }
    const auto site = block.instructions.back();
    const auto& section = code_section(site, block.end);
    const auto& decoded = decoder_.decode(section.bytes.subspan(site - section.rva, block.end - site),
                                          virtual_address(site), site);
    const auto& x86 = decoded.detail->x86;
    return decoded.id == X86_INS_JMP && x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM &&
           static_cast<std::uint32_t>(x86.operands[0].imm) == virtual_address(target);
}

void Lifter::emit_block(Rva start, const Block& block, std::string_view linkage, const FunctionAbi& abi,
                        ReturnAbi return_abi, bool guard_code_writes, const auto& append_helper,
                        bool tail_entry, std::optional<Rva> tail_target) {
    if (block.instructions.empty() || block.instructions.front() != start || block.end <= start) {
        throw std::runtime_error(std::format("Invalid CFG block at RVA 0x{:08x}", start));
    }
    const auto& section = code_section(start, block.end);
    std::ostringstream output;
    Rva helper_rva{};
    std::size_t count{};
    for (std::size_t i = 0; i < block.instructions.size(); ++i) {
        const auto rva = block.instructions[i];
        if (rva < start || rva >= block.end) {
            throw std::runtime_error(std::format("CFG instruction RVA 0x{:08x} lies outside its block", rva));
        }
        const auto va = virtual_address(rva);
        const auto& decoded = decoder_.decode(section.bytes.subspan(rva - section.rva, block.end - rva), va, rva);
        const bool last = i + 1 == block.instructions.size();
        const auto next = last ? block.end : block.instructions[i + 1];
        if (std::uint64_t{rva} + decoded.size != next) {
            throw std::runtime_error(std::format("CFG instruction boundary disagrees with PE32 at RVA 0x{:08x}", rva));
        }
        if (!count) {
            helper_rva = rva;
            output << std::format("{}void {}(GuestContext& ctx) {{\n",
                                  tail_entry && rva == start ? "" : linkage, mangle("block", rva));
        }
        output << std::format("    ctx.eip = {};\n", hex(va));
        const x86::CallSignature* callee = nullptr;
        if (!abi.empty() && decoded.id == X86_INS_CALL) {
            const auto& operands = decoded.detail->x86;
            if (operands.op_count == 1 && operands.operands[0].type == X86_OP_IMM) {
                const auto address = static_cast<std::uint32_t>(operands.operands[0].imm);
                if (address >= image_.image_base) {
                    if (const auto known = abi.find(address - image_.image_base); known != abi.end()) {
                        callee = &known->second;
                    }
                }
            }
        }
        const auto jump_override = jump_overrides_.find(rva);
        if (jump_override != jump_overrides_.end()) {
            emit_jump_override(output, rva, decoded, block, jump_override->second);
        }
        const bool terminated = jump_override != jump_overrides_.end() ||
                                emit_instruction(output, rva, decoded, virtual_address(next), callee, return_abi);
        if (last && tail_target) {
            output << std::format("    ctx.tail_dispatch = {{ctx.eip, &step, &{}}};\n",
                                  mangle("block", *tail_target));
        }
        if (terminated && !last) {
            if (decoded.id != X86_INS_CALL) {
                unsupported(rva, decoded, "terminal instruction appears before the end of a CFG block");
            }
        }
        ++count;
        if (terminated || last || count == instructions_per_helper) {
            // A chunk returns through the dispatcher just like a guest CALL continuation.
            if (!terminated) {
                output << std::format("    ctx.eip = {};\n", hex(virtual_address(next)));
            }
            output << "}\n\n";
            append_helper(helper_rva, next, count, std::move(output).str());
            output = std::ostringstream{};
            count = 0;
        } else if (guard_code_writes) {
            // Complete the current guest instruction before yielding. The dispatcher must
            // reconsider the next instruction because it may now contain different bytes.
            output << std::format("    if (ctx.code_write_pending) {{ ctx.eip = {}; return; }}\n",
                                  hex(virtual_address(next)));
        }
    }
}

void Lifter::emit_dispatch(std::ostream& output, std::string_view name, const auto& dispatch,
                           bool inline_definition) const {
    output << (inline_definition ? "inline " : "") << "bool " << name
           << "(GuestContext& ctx) {\n    switch (ctx.eip) {\n";
    for (const auto rva : dispatch) {
        output << std::format("    case {}: {}(ctx); return true;\n", hex(virtual_address(rva)), mangle("block", rva));
    }
    output << "    default: return false;\n    }\n}\n\n";
}

void Lifter::run(std::ostream& output, std::optional<Rva> root) {
    const auto selected = select(root);
    if (selected.empty()) {
        throw std::runtime_error("CFG contains no selected executable basic blocks");
    }

    std::ostringstream code;
    code << "#pragma once\n\n#include \"x86_lift_runtime.hpp\"\n#include \"x86_x87.hpp\"\n\n"
            "namespace pirates::lifted {\n\n"
            "using x86::Alu;\nusing x86::Condition;\nusing x86::GuestContext;\n"
            "using x86::Operand;\nusing x86::Reg;\n\n";
    code << std::format("inline constexpr std::uint32_t entry_va = {};\n\n",
                        hex(virtual_address(root.value_or(image_.entry_rva))));

    std::vector<Rva> dispatch;
    const FunctionAbi untyped;
    for (const auto rva : selected) {
        emit_block(rva, blocks_.at(rva), "inline ", untyped, {}, false,
                   [&](Rva target, Rva, std::size_t, const std::string& helper) {
            if (!dispatch.empty() && target <= dispatch.back()) {
                throw std::runtime_error(std::format("Duplicate or unordered lifted target at RVA 0x{:08x}", target));
            }
            dispatch.push_back(target);
            code << helper;
        });
    }

    emit_dispatch(code, "step", dispatch, true);
    code << "} // namespace pirates::lifted\n";
    output << code.str();
    if (!output) {
        throw std::runtime_error("Could not write lifted C++");
    }
}

std::vector<LiftShard> Lifter::run_sharded(std::optional<Rva> root, std::size_t blocks_per_shard,
                                         std::span<const LiftOverride> overrides,
                                         std::span<const LiftFunctionAbi> abi,
                                         std::span<const Rva> startup_entries) {
    if (blocks_per_shard == 0) {
        throw std::invalid_argument("The number of blocks per shard must be positive");
    }

    FunctionAbi function_abi;
    for (const auto& function : abi) {
        if (!functions_.contains(function.rva) || !blocks_.contains(function.rva)) {
            throw std::runtime_error(std::format("ABI RVA 0x{:08x} is not a CFG function entry", function.rva));
        }
        static_cast<void>(x86::callee_pop_bytes(function.signature));
        if (!function_abi.try_emplace(function.rva, function.signature).second) {
            throw std::runtime_error(std::format("Duplicate ABI at RVA 0x{:08x}", function.rva));
        }
    }

    Overrides replacements;
    for (const auto& replacement : overrides) {
        if (!functions_.contains(replacement.rva) || !blocks_.contains(replacement.rva)) {
            throw std::runtime_error(std::format("Override RVA 0x{:08x} is not a CFG function entry", replacement.rva));
        }
        if (!replacements.try_emplace(replacement.rva, replacement).second) {
            throw std::runtime_error(std::format("Duplicate override at RVA 0x{:08x}", replacement.rva));
        }
        if (const auto known = function_abi.find(replacement.rva); known != function_abi.end()) {
            if (replacement.stack_bytes != x86::callee_pop_bytes(known->second)) {
                throw std::runtime_error(std::format("Override stack cleanup disagrees with ABI at RVA 0x{:08x}",
                                                     replacement.rva));
            }
        }
    }

    const auto entry = root.value_or(image_.entry_rva);
    auto selected = select(entry, replacements);
    for (const auto startup : startup_entries) {
        auto startup_blocks = select(startup, replacements);
        selected.merge(startup_blocks);
    }
    const auto return_abis = block_return_abis(function_abi, replacements);

    std::ostringstream header;
    header << "#pragma once\n\n#include \"x86_call_abi.hpp\"\n#include <optional>\n\n"
              "namespace pirates::lifted {\n\n"
              "using x86::GuestContext;\n\n";
    header << std::format("inline constexpr std::uint32_t entry_va = {};\n\n", hex(virtual_address(entry)));
    const auto entry_abi = function_abi.find(entry);
    header << "inline constexpr std::optional<x86::CallSignature> entry_signature = "
           << (entry_abi != function_abi.end() ? emit_signature(entry_abi->second) : "std::nullopt") << ";\n\n";
    header << "[[nodiscard]] bool step(GuestContext& ctx);\n"
              "[[nodiscard]] std::uint32_t function_at(std::uint32_t address);\n"
              "[[nodiscard]] std::uint32_t block_end(std::uint32_t address);\n"
              "[[nodiscard]] bool is_replacement(std::uint32_t address);\n\n"
              "} // namespace pirates::lifted\n";
    std::vector<LiftShard> files{
        {"lifted_program.hpp", std::move(header).str()},
        {"lift_warnings_begin.hpp", "// Include after the generated source's ordinary headers.\n"
                                    "#if defined(__clang__)\n"
                                    "#pragma clang diagnostic push\n"
                                    "#pragma clang diagnostic ignored \"-Wunused-parameter\"\n"
                                    "#elif defined(_MSC_VER)\n"
                                    "#pragma warning(push)\n#pragma warning(disable : 4100)\n#endif\n"},
        {"lift_warnings_end.hpp", "// Pair with lift_warnings_begin.hpp in the same generated source.\n"
                                  "#if defined(__clang__)\n#pragma clang diagnostic pop\n"
                                  "#elif defined(_MSC_VER)\n#pragma warning(pop)\n#endif\n"},
    };

    struct Route {
        Rva first;
        Rva last;
        std::string symbol;
    };
    std::map<Rva, std::optional<Rva>> block_owners;
    for (const auto& [function, blocks] : functions_) {
        for (const auto block : blocks) {
            if (!selected.contains(block)) {
                continue;
            }
            const auto [owner, inserted] = block_owners.try_emplace(block, function);
            if (!inserted && owner->second != function) {
                owner->second.reset();
            }
        }
    }

    std::map<Rva, Rva> tail_transfers;
    std::set<Rva> tail_entries;
    for (const auto& [source, owner] : block_owners) {
        const auto& successors = blocks_.at(source).successors;
        if (!owner || successors.size() != 1 || replacements.contains(source)) {
            continue;
        }
        const auto target = successors.front();
        if (target != *owner && selected.contains(target) && functions_.contains(target) &&
            !replacements.contains(target) && ends_with_direct_jump(blocks_.at(source), target)) {
            tail_transfers.emplace(source, target);
            tail_entries.insert(target);
        }
    }

    std::vector<Route> routes;
    std::ostringstream body;
    std::vector<Rva> dispatch;
    std::vector<std::pair<Rva, Rva>> owned_sites;
    std::vector<std::pair<Rva, Rva>> helper_ranges;
    std::vector<Rva> replacement_sites;
    std::set<Rva> tail_references;
    std::optional<Rva> last_target;
    std::size_t instruction_count = 0;
    const auto helper_limit = std::min(blocks_per_shard, helpers_per_shard);

    const auto flush_shard = [&] {
        if (dispatch.empty()) {
            return;
        }
        auto symbol = mangle("shard", dispatch.front());
        std::ostringstream code;
        emit_shard_includes(code, body.view());
        code << generated_source_begin
             << "using x86::Alu;\nusing x86::Condition;\nusing x86::Operand;\nusing x86::Reg;\n\n";
        if (!tail_references.empty()) {
            code << "bool step(GuestContext& ctx);\n";
            for (const auto target : tail_references) {
                code << std::format("void {}(GuestContext& ctx);\n", mangle("block", target));
            }
        }
        code << body.view();
        emit_dispatch(code, symbol, dispatch, false);
        if (owned_sites.empty()) {
            code << std::format("std::uint32_t {}_function_at(std::uint32_t) {{ return 0; }}\n\n", symbol);
        } else {
            code << std::format("std::uint32_t {}_function_at(std::uint32_t address) {{\n"
                                "    switch (address) {{\n", symbol);
            for (const auto& [site, owner] : owned_sites) {
                code << std::format("    case {}: return {};\n", hex(virtual_address(site)), hex(virtual_address(owner)));
            }
            code << "    default: return 0;\n    }\n}\n\n";
        }
        code << std::format("std::uint32_t {}_block_end(std::uint32_t address) {{\n"
                            "    switch (address) {{\n", symbol);
        for (const auto& [begin, end] : helper_ranges) {
            code << std::format("    case {}: return {};\n", hex(virtual_address(begin)), hex(virtual_address(end)));
        }
        code << "    default: return 0;\n    }\n}\n\n";
        if (replacement_sites.empty()) {
            code << std::format("bool {}_is_replacement(std::uint32_t) {{ return false; }}\n\n", symbol);
        } else {
            code << std::format("bool {}_is_replacement(std::uint32_t address) {{\n"
                                "    switch (address) {{\n", symbol);
            for (const auto site : replacement_sites) {
                code << std::format("    case {}: return true;\n", hex(virtual_address(site)));
            }
            code << "    default: return false;\n    }\n}\n\n";
        }
        code << generated_source_end;
        files.push_back({std::format("lift_{:04}.cpp", routes.size()), std::move(code).str()});
        routes.push_back({dispatch.front(), dispatch.back(), std::move(symbol)});
        dispatch.clear();
        owned_sites.clear();
        helper_ranges.clear();
        replacement_sites.clear();
        tail_references.clear();
        instruction_count = 0;
        body = std::ostringstream{};
    };

    const auto append_helper = [&](Rva target, Rva end, std::size_t count, const std::string& helper,
                                   std::optional<Rva> owner, bool watches_raw_writes = false,
                                   std::optional<Rva> outgoing_tail = {}) {
        if (last_target && target <= *last_target) {
            throw std::runtime_error(std::format("Duplicate or unordered lifted target at RVA 0x{:08x}", target));
        }
        if (dispatch.size() == helper_limit || count > instructions_per_shard - instruction_count) {
            flush_shard();
        }
        last_target = target;
        dispatch.push_back(target);
        helper_ranges.emplace_back(target, end);
        if (watches_raw_writes) {
            replacement_sites.push_back(target);
        }
        if (outgoing_tail) {
            tail_references.insert(*outgoing_tail);
        }
        if (functions_.contains(target)) {
            owned_sites.emplace_back(target, target);
        } else if (owner) {
            owned_sites.emplace_back(target, *owner);
        }
        instruction_count += count;
        body << helper;
    };

    for (const auto rva : selected) {
        const auto replacement = replacements.find(rva);
        if (replacement == replacements.end()) {
            const auto info = return_abis.find(rva);
            const auto owner = block_owners.find(rva);
            const auto unique_owner = owner != block_owners.end() ? owner->second : std::nullopt;
            const auto transfer = tail_transfers.find(rva);
            const auto tail_target = transfer != tail_transfers.end() ? std::optional{transfer->second} : std::nullopt;
            const auto& block = blocks_.at(rva);
            emit_block(rva, block, "static ", function_abi,
                       info != return_abis.end() ? info->second : ReturnAbi{}, true,
                       [&](Rva target, Rva end, std::size_t count, const std::string& helper) {
                           append_helper(target, end, count, helper, unique_owner, false,
                                         end == block.end ? tail_target : std::nullopt);
                       }, tail_entries.contains(rva), tail_target);
        } else {
            const auto known = function_abi.find(rva);
            const auto& override = replacement->second;
            const auto symbol = mangle("block", rva);
            if (override.body.empty()) {
                const auto cleanup = known != function_abi.end()
                    ? std::format("x86::ret_abi(ctx, {}u, {})", override.stack_bytes, emit_signature(known->second))
                    : std::format("ret(ctx, {}u)", override.stack_bytes);
                append_helper(rva, rva + 1, 1, std::format("static void {}(GuestContext& ctx) {{\n"
                                                  "    ctx.gpr[static_cast<std::size_t>(Reg::eax)] = {};\n"
                                                  "    {};\n"
                                                  "}}\n\n", symbol, hex(override.eax), cleanup), rva);
            } else {
                append_helper(rva, rva + 1, 1, std::format("void {}(GuestContext& ctx);\n\n", symbol), rva, true);
                const auto cleanup = known != function_abi.end()
                    ? std::format("x86::ret_abi(context, {}u, {})", override.stack_bytes, emit_signature(known->second))
                    : std::format("ret(context, {}u)", override.stack_bytes);
                std::ostringstream code;
                emit_shard_includes(code, cleanup);
                code << "#include <stdexcept>\n\nnamespace pirates::lifted {\n\nusing x86::GuestContext;\n\n"
                     << "using x86::Alu;\nusing x86::Condition;\nusing x86::Operand;\nusing x86::Reg;\n\n"
                     << std::format("void {}(GuestContext& context) {{\n", symbol)
                     << "    const auto esp = static_cast<std::size_t>(Reg::esp);\n"
                        "    const auto entry_esp = context.gpr[esp];\n"
                        "    []([[maybe_unused]] GuestContext& ctx) {\n"
                     << body_include(override.body)
                     << "    }(context);\n"
                        "    if (context.gpr[esp] != entry_esp) {\n"
                        "        throw std::runtime_error(\"Replacement returned with an unbalanced ESP\");\n"
                        "    }\n"
                     << std::format("    {};\n}}\n\n", cleanup) << "} // namespace pirates::lifted\n";
                files.push_back({std::format("lift_override_{:08x}.cpp", rva), std::move(code).str(), override.body});
            }
        }
    }
    flush_shard();

    // Bound both the declaration count and function body in every routing translation unit.
    const auto emit_routes = [&](std::string filename, std::string_view symbol, std::span<const Route> children,
                                 bool root_route = false) {
        constexpr std::array lookups{
            std::pair{"std::uint32_t", "function_at"},
            std::pair{"std::uint32_t", "block_end"},
            std::pair{"bool", "is_replacement"},
        };
        std::ostringstream code;
        code << generated_runtime_include << generated_source_begin;
        for (const auto& child : children) {
            code << std::format("bool {}(GuestContext& ctx);\n", child.symbol);
            for (const auto& [type, lookup] : lookups) {
                code << std::format("{} {}_{}(std::uint32_t address);\n", type, child.symbol, lookup);
            }
        }
        code << std::format("\nbool {}(GuestContext& ctx) {{\n", symbol);
        if (root_route && !tail_transfers.empty()) {
            code << "    const auto tail = ctx.tail_dispatch;\n"
                    "    ctx.tail_dispatch = {};\n"
                    "    if (tail.program == &step && tail.eip == ctx.eip) {\n"
                    "        tail.block(ctx);\n"
                    "        return true;\n"
                    "    }\n";
        }
        for (const auto& child : children) {
            code << std::format("    if (ctx.eip <= {}) return {}(ctx);\n", hex(virtual_address(child.last)),
                                child.symbol);
        }
        code << "    return false;\n}\n\n";
        for (const auto& [type, lookup] : lookups) {
            const auto name = root_route ? lookup : std::format("{}_{}", symbol, lookup);
            code << std::format("{} {}(std::uint32_t address) {{\n", type, name);
            for (const auto& child : children) {
                code << std::format("    if (address <= {}) return {}_{}(address);\n",
                                    hex(virtual_address(child.last)), child.symbol, lookup);
            }
            code << "    return {};\n}\n\n";
        }
        code << generated_source_end;
        files.push_back({std::move(filename), std::move(code).str()});
    };
    for (std::size_t level = 0; routes.size() > route_fanout; ++level) {
        std::vector<Route> parents;
        for (std::size_t index = 0; index < routes.size(); index += route_fanout) {
            const auto children = std::span(routes).subspan(index, std::min(route_fanout, routes.size() - index));
            auto symbol = mangle(std::format("route_{}", level), children.front().first);
            emit_routes(std::format("lift_route_{}_{:04}.cpp", level, parents.size()), symbol, children);
            parents.push_back({children.front().first, children.back().last, std::move(symbol)});
        }
        routes = std::move(parents);
    }
    emit_routes("lift_dispatch.cpp", "step", routes, true);
    return files;
}

} // namespace

void lift_pe32(const Pe32AnalysisImage& image, const nlohmann::json& cfg, std::ostream& output,
               std::optional<std::uint32_t> root) {
    Lifter(image, cfg).run(output, root);
}

std::vector<LiftShard> lift_pe32_shards(const Pe32AnalysisImage& image, const nlohmann::json& cfg,
                                       std::optional<std::uint32_t> root, std::size_t blocks_per_shard,
                                       std::span<const LiftOverride> overrides,
                                       std::span<const LiftFunctionAbi> abi,
                                       std::span<const std::uint32_t> startup_entries) {
    return Lifter(image, cfg).run_sharded(root, blocks_per_shard, overrides, abi, startup_entries);
}

} // namespace pirates
