#include "pe32_cfg.hpp"

#include <capstone/capstone.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using Json = nlohmann::json;
using Rva = std::uint32_t;

enum class Flow { next, call, jump, conditional, stop };
enum Origin : unsigned { entry = 1u, exported = 2u, direct_call = 4u, prologue = 8u, configured = 16u };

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
    x86_reg operand_reg{X86_REG_INVALID};
    bool restores_frame{};

    Rva end() const noexcept { return rva + size; }
};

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

std::optional<OperandMemory> dword_memory(const cs_x86_op& operand) {
    if (operand.type == X86_OP_MEM && operand.size == 4 &&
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
                result.memory = dword_memory(operand);
                if (result.opcode == X86_INS_JMP && operand.type == X86_OP_REG && operand.size == 4) {
                    result.operand_reg = operand.reg;
                }
            }
        } else if (x86.op_count == 2 && x86.operands[0].type == X86_OP_REG && x86.operands[0].size == 4) {
            const auto& source = x86.operands[1];
            if (result.opcode == X86_INS_MOV) {
                result.memory = dword_memory(source);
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
    std::optional<JumpTable> jump_table(std::map<Rva, Instruction>::const_iterator jump) const;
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
    std::deque<Rva> work_;
};

Analysis::Analysis(const Pe32AnalysisImage& image, std::span<const Pe32JumpTableOverride> jump_overrides)
    : image_(image) {
    for (const auto& section : image_.sections) {
        if (section.name == ".text" && section.executable && !section.bytes.empty()) {
            text_.push_back(&section);
        }
    }
    if (text_.empty()) {
        throw std::runtime_error("PE32 image has no file-backed executable .text section");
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
        return JumpTable{table_rva, {override->second.begin(), override->second.end()}, true};
    }

    // Every interior instruction must be reached only by falling through from the previous instruction.
    const auto predecessor = [&](auto current) {
        if (current == instructions_.begin() || branch_targets_.contains(current->first) || seeds_.contains(current->first)) {
            return instructions_.end();
        }
        const auto previous = std::prev(current);
        return previous->second.end() == current->first ? previous : instructions_.end();
    };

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
    const auto guard = predecessor(indexed);
    if (guard == instructions_.end() ||
        (guard->second.opcode != X86_INS_JA && guard->second.opcode != X86_INS_JAE) || !guard->second.direct) {
        return std::nullopt;
    }
    const auto compare = predecessor(guard);
    if (compare == instructions_.end() || !compare->second.bound || compare->second.bound->reg != memory->index ||
        (*guard->second.direct >= compare->first && *guard->second.direct < jump->second.end()) ||
        code_at(*guard->second.direct).empty()) {
        return std::nullopt;
    }

    const auto table_rva = to_rva(image_.image_base, memory->address);
    if (!table_rva) {
        return std::nullopt;
    }
    const auto data = image_.bytes_at(*table_rva);
    const auto count = std::uint64_t{compare->second.bound->bound} + (guard->second.opcode == X86_INS_JA ? 1 : 0);
    if (!count || count > data.size() / sizeof(std::uint32_t) ||
        std::uint64_t{*table_rva} + count * 4 > std::numeric_limits<Rva>::max() ||
        intersects_decoded(*table_rva, static_cast<Rva>(*table_rva + count * 4))) {
        return std::nullopt;
    }

    JumpTable table{*table_rva, {}};
    for (std::size_t index = 0; index < count; ++index) {
        std::uint32_t address{};
        static_assert(std::endian::native == std::endian::little);
        std::memcpy(&address, data.data() + 4 * index, sizeof(address));
        address += relative_base; // DWORD arithmetic matches x86 ADD for signed table displacements.
        const auto target = to_rva(image_.image_base, address);
        if (!target || code_at(*target).empty() || intersects_decoded(*target, *target) ||
            (*target >= guard->first && *target < jump->second.end()) ||
            (*target >= *table_rva && *target < *table_rva + count * 4)) {
            return std::nullopt;
        }
        table.targets.push_back(*target);
    }
    return table;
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
        if (instruction.flow == Flow::next || instruction.flow == Flow::call || instruction.flow == Flow::conditional) {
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
            const bool in_table = std::ranges::any_of(tables_, [rva](const auto& entry) {
                const auto& table = entry.second;
                return !table.overridden && table.table_rva && rva >= *table.table_rva &&
                       rva - *table.table_rva < table.targets.size() * 4;
            });
            if (in_table) {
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
