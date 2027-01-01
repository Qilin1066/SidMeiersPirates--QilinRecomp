#include "d3d9_shader.hpp"

#include <algorithm>
#include <bit>
#include <compare>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>

#include "strf.hpp"

// Semantics where D3D9 hardware and IEEE arithmetic differ:
// - rcp and rsq of zero are FLT_MAX, log of zero is -FLT_MAX, and their results, exp's and pow's are always finite.
// - Zero times anything is zero. Products are written out with that rule only where an operand may have become
//   infinite: in a register computed from rcp, rsq, log, exp, pow or lit (see hot_). Elsewhere it is ordinary
//   arithmetic, which gives the same result for finite operands.
// - _sat of NaN is zero.
namespace pirates::d3d9::detail {
namespace {

namespace op = spv::op;
namespace glsl = spv::glsl;
using qilin::strf;

// Shader model 1-3 token values from the D3D9 wire format.
enum class Opcode : std::uint16_t {
    nop = 0, mov = 1, add = 2, sub = 3, mad = 4, mul = 5, rcp = 6, rsq = 7, dp3 = 8, dp4 = 9,
    min = 10, max = 11, slt = 12, sge = 13, exp = 14, log = 15, lit = 16, dst = 17, lrp = 18, frc = 19,
    m4x4 = 20, m4x3 = 21, m3x4 = 22, m3x3 = 23, m3x2 = 24, call = 25, callnz = 26, loop = 27, ret = 28,
    endloop = 29, label = 30, dcl = 31, pow = 32,
    crs = 33, sgn = 34, abs = 35, nrm = 36, sincos = 37, rep = 38, endrep = 39, if_ = 40, ifc = 41, else_ = 42,
    endif = 43, break_ = 44, breakc = 45, mova = 46, defb = 47, defi = 48,
    texcoord = 64, texkill = 65, texld = 66, texbem = 67, texbeml = 68, texreg2ar = 69, texreg2gb = 70,
    texm3x2pad = 71, texm3x2tex = 72, texm3x3pad = 73, texm3x3tex = 74, texm3x3spec = 76, texm3x3vspec = 77,
    expp = 78, logp = 79, cnd = 80, def = 81, texreg2rgb = 82, texdp3tex = 83, texm3x2depth = 84,
    texdp3 = 85, texm3x3 = 86, texdepth = 87, cmp = 88, bem = 89,
    dp2add = 90, dsx = 91, dsy = 92,
    texldd = 93, setp = 94, texldl = 95, breakp = 96,
    phase = 0xfffd, comment = 0xfffe, end = 0xffff,
};

enum class TextureControl : unsigned { none = 0, project = 1, bias = 2 };

constexpr bool legacy_dependent_texture(Opcode opcode) noexcept {
    return opcode == Opcode::texreg2ar || opcode == Opcode::texreg2gb ||
           opcode == Opcode::texdp3 || opcode == Opcode::texdp3tex ||
           opcode == Opcode::texm3x2pad || opcode == Opcode::texm3x2tex || opcode == Opcode::texm3x2depth ||
           opcode == Opcode::texm3x3pad || opcode == Opcode::texm3x3;
}
// The last row of a 3x3 texture matrix.
constexpr bool texture_matrix_end(Opcode opcode) noexcept {
    return opcode == Opcode::texm3x3 || opcode == Opcode::texm3x3tex || opcode == Opcode::texm3x3spec ||
           opcode == Opcode::texm3x3vspec;
}
constexpr bool other_legacy_texture(Opcode opcode) noexcept {
    return opcode == Opcode::texbem || opcode == Opcode::texbeml || opcode == Opcode::texreg2rgb ||
           (texture_matrix_end(opcode) && opcode != Opcode::texm3x3);
}
// Results may be as large as FLT_MAX, and products of them infinite.
constexpr bool makes_huge(Opcode opcode) noexcept {
    return opcode == Opcode::rcp || opcode == Opcode::rsq || opcode == Opcode::exp || opcode == Opcode::expp ||
           opcode == Opcode::log || opcode == Opcode::logp || opcode == Opcode::pow || opcode == Opcode::lit;
}

enum class File : unsigned {
    temporary = 0, input = 1, constant = 2, texture = 3, raster = 4, color = 5,
    output = 6, integer = 7, target = 8, depth = 9, sampler = 10, boolean = 14, loop = 15, misc = 17,
    label = 18, predicate = 19,
};

struct Register {
    File file;
    unsigned index;
    auto operator<=>(const Register&) const = default;
};

struct Attribute {
    Register reg;
    unsigned location;
    unsigned components;
    bool centroid = false;
    bool position = false; // A built-in rather than a location.
    unsigned usage = 0;
    unsigned index = 0;
};

// An instruction parameter with the address register token that follows it from shader model 2.
struct Operand {
    std::uint32_t token{};
    std::uint32_t relative{};
    constexpr operator std::uint32_t() const noexcept { return token; }
    [[nodiscard]] constexpr Operand offset(unsigned registers) const noexcept { return {token + registers, relative}; }
};
using Operands = std::span<const Operand>;

constexpr Register pixel_position{File::misc, 0};
constexpr Register pixel_face{File::misc, 1};
constexpr Register legacy_depth{File::depth, 0}; // ps_1_x has no such register of its own.
constexpr unsigned no_varying = 31; // The point size output.
constexpr std::size_t max_shader_words = 262144;
constexpr unsigned files = 20;
constexpr unsigned registers_per_file = 32;

Register reg_of(std::uint32_t token) {
    return {static_cast<File>(((token >> 28) & 7u) | ((token >> 8) & 0x18u)), token & 0x7ffu};
}
constexpr unsigned slot_of(Register reg) { return static_cast<unsigned>(reg.file) * registers_per_file + reg.index; }
constexpr unsigned write_mask(std::uint32_t token) { return (token >> 16) & 15u; }
constexpr unsigned swizzle_of(std::uint32_t token) { return (token >> 16) & 0xffu; }
constexpr unsigned modifier_of(std::uint32_t token) { return (token >> 24) & 15u; }
constexpr bool has_replicate_swizzle(std::uint32_t token) {
    return swizzle_of(token) == (swizzle_of(token) & 3u) * 0x55u;
}
constexpr bool unmodified(std::uint32_t token) { return ((token >> 16) & 0xfffu) == identity_swizzle; }

} // namespace

class ShaderCode::Translator {
public:
    Translator(Code& code, std::span<const std::uint32_t> words, ShaderLinks links)
        : c_(code), links_(std::move(links)), words_(words) {
        parse_header();
        loops_hot_ = scan_loops();
        main_ = c_.b.id();
        c_.b.begin_function(main_);
        parse_instructions();
        c_.b.end_function();
        describe();
    }

    void store_masked(unsigned slot, unsigned mask, Val value) {
        const Id pointer = variable(slot);
        if (mask != 15) value = blend(mask, value, c_.load(pointer, 4));
        c_.store(pointer, value);
    }
    Val load_slot(unsigned slot) { return c_.load(variable(slot), 4); }
    void run();

    ShaderInfo info_;

private:
    [[noreturn]] void fail(const std::string& detail) const {
        throw std::invalid_argument(strf("D3D9 DWORD %zu: %s", offset_, detail.c_str()));
    }

    [[nodiscard]] bool vertex() const { return info_.stage == ProgramStage::vertex; }
    [[nodiscard]] unsigned model() const { return info_.model; }
    [[nodiscard]] unsigned minor_version() const { return info_.minor; }
    [[nodiscard]] bool legacy_pixel() const { return !vertex() && model() == 1; }
    [[nodiscard]] bool phased_pixel() const { return legacy_pixel() && minor_version() == 4; }
    [[nodiscard]] unsigned constant_limit() const {
        return vertex() ? 256u : model() == 1 ? 8u : model() == 2 ? 32u : 224u;
    }
    [[nodiscard]] unsigned temporary_limit() const {
        return model() != 1 ? 32u : vertex() ? 12u : minor_version() == 4 ? 6u : 2u;
    }
    [[nodiscard]] bool known(Register reg) const {
        return reg.index < registers_per_file && variables_[slot_of(reg)] != 0;
    }
    [[nodiscard]] bool in_flow() const { return !open_blocks_.empty(); }

    // Parsing
    void check_parameter(std::uint32_t token, bool relative = false) const;
    unsigned varying_location(unsigned usage, unsigned index) const;
    void add_attribute(std::vector<Attribute>& attributes, Attribute attribute);
    void declare(Operands operands);
    void define(Operands operands);
    std::size_t arity(Opcode opcode) const;
    void parse_header();
    void parse_instructions();
    bool scan_loops() const;
    void instruction(Opcode opcode, TextureControl control, Operands operands);
    void select_output(Register reg, unsigned mask);
    void describe();

    // Registers
    Id variable(unsigned slot);
    Id variable(Register reg) { return variable(slot_of(reg)); }
    Id address_register();
    Id loop_register();
    Id predicate_register();
    Val blend(unsigned mask, Val value, Val current);
    Val source(Operand operand);
    Val constant_register(Operand operand, unsigned index, bool relative);
    Id relative_index(Operand operand);
    void assign(Register reg, unsigned mask, Val value);
    void write(Register reg, unsigned mask, Val value, bool hot);
    void flush();

    // Arithmetic under the D3D9 zero rule, where hot_ asks for it
    Val mul(Val x, Val y) { return hot_ ? c_.mul_zero(x, y) : c_.mul(x, y); }
    Val dot(Val x, Val y) { return hot_ ? c_.dot_zero(x, y) : c_.dot(x, y); }
    Val finite(Val x) { return c_.clamp(x, -float_max, float_max); }
    Val reciprocal(Val x);
    Val reciprocal_root(Val x);
    Val logarithm(Val x);
    Val exponential(Val x) { return c_.call(glsl::NMin, c_.call(glsl::Exp2, x), c_.num(float_max)); }

    Val expression(Opcode opcode, Operands args);
    Val texture(Opcode opcode, TextureControl control, Operands operands);
    Id comparison(unsigned control, Val left, Val right) const;

    // Textures of pixel shader model 1
    void legacy_texture(Opcode opcode, Operands operands);
    void phased_texture(Opcode opcode, Operands operands);
    void texture_kill(std::uint32_t token);
    Val coordinate(unsigned stage) { // The whole interpolated set.
        info_.coordinates |= 1u << stage;
        return links_.input(texcoord_varying + stage);
    }
    Val lookup(unsigned stage, Val vector);
    Val projected(unsigned stage);
    Val bump(unsigned stage, Val value);
    Val luminance(unsigned stage, Val value);
    void store_depth(Val depth);

    // Flow control
    bool flow_control(Opcode opcode, unsigned control, Operands operands);
    Id boolean(Operand operand);
    Id integer(Operand operand, unsigned lane);
    Id function(unsigned label);
    void close_block(std::initializer_list<Opcode> openers);

    Code& c_;
    ShaderLinks links_;
    std::span<const std::uint32_t> words_;
    std::size_t offset_{};
    Id main_{};

    std::array<Id, files * registers_per_file> variables_{};
    std::array<bool, files * registers_per_file> hot_registers_{};
    bool hot_ = false;       // An operand of the current instruction may be infinite.
    bool loops_hot_ = false; // With loops or subroutines the order of the text is not that of execution.
    Id address_{};
    Id loop_{};
    Id predicate_{};

    unsigned pixel_position_mask_{};
    bool executable_ = false;
    unsigned position_written_{};
    bool depth_written_ = false;
    bool legacy_color_written_ = false;
    bool phase_seen_ = false;
    bool coissue_ = false;
    std::map<unsigned, std::array<std::uint32_t, 4>> constants_;
    std::map<unsigned, std::array<std::uint32_t, 4>> int_definitions_;
    std::map<unsigned, bool> bool_definitions_;
    std::uint32_t declared_samplers_{};
    std::uint32_t legacy_texture_writes_{};
    struct LegacyMatrix {
        Opcode pad;
        unsigned first_row;
        Register source;
        Val u{};
        Val v{};
        bool second_row{};
    };
    std::optional<LegacyMatrix> legacy_matrix_;
    std::vector<Attribute> inputs_;
    std::vector<Attribute> outputs_;
    std::optional<Operand> predicated_;
    std::vector<Operand> operands_;
    std::vector<Opcode> open_blocks_;
    struct LoopState {
        Id counter;
        Id step;  // LOOP only.
        Id saved; // LOOP only: aL outside the loop.
    };
    std::vector<LoopState> loops_;
    std::map<unsigned, Id> functions_; // By label.
    std::set<unsigned> labels_;
    std::set<unsigned> called_labels_;
    struct Assignment {
        Register reg;
        unsigned mask;
        Val value;
        bool hot;
    };
    // ps_1_x: an arithmetic result is held back until the next instruction is known not to be coissued with it.
    std::optional<Assignment> pending_;
};

// ---- Registers

Id ShaderCode::Translator::variable(unsigned slot) {
    auto& id = variables_[slot];
    if (!id) {
        const auto file = static_cast<File>(slot / registers_per_file);
        const bool output = vertex() && (file == File::output || file == File::color);
        id = c_.variable(4, output ? c_.vec({0, 0, 0, 1}).id : c_.num(0, 4).id);
    }
    return id;
}
Id ShaderCode::Translator::address_register() {
    if (!address_) {
        const Id zero = c_.b.c_int(0);
        const Id type = c_.b.t_ivec(4);
        address_ = c_.b.var(spv::Storage::Private, type, c_.b.c_composite(type, {zero, zero, zero, zero}));
    }
    return address_;
}
Id ShaderCode::Translator::loop_register() {
    if (!loop_) loop_ = c_.b.var(spv::Storage::Private, c_.i32, c_.b.c_int(0));
    return loop_;
}
Id ShaderCode::Translator::predicate_register() {
    if (!predicate_) {
        const Id no = c_.b.c_bool(false);
        const Id type = c_.b.t_bvec(4);
        predicate_ = c_.b.var(spv::Storage::Private, type, c_.b.c_composite(type, {no, no, no, no}));
    }
    return predicate_;
}

Val ShaderCode::Translator::blend(unsigned mask, Val value, Val current) {
    const auto at = [&](unsigned lane) { return mask & (1u << lane) ? 4 + lane : lane; };
    return {c_.b.shuffle(c_.v4, current.id, value.id, {at(0), at(1), at(2), at(3)}), 4};
}

void ShaderCode::Translator::check_parameter(std::uint32_t token, bool relative) const {
    if ((token & 0x80000000u) == 0 || (token & (relative ? 0x0000c000u : 0x0000e000u)) != 0) {
        fail("invalid register token or unsupported relative addressing");
    }
}

Id ShaderCode::Translator::relative_index(Operand operand) {
    auto& b = c_.b;
    Id address = 0;
    if (model() > 1) {
        const auto reg = reg_of(operand.relative);
        if (reg == Register{File::loop, 0}) {
            address = b.load(c_.i32, loop_register());
        } else if (reg == Register{File::texture, 0} && vertex()) {
            address = b.extract(c_.i32, b.load(b.t_ivec(4), address_register()), swizzle_of(operand.relative) & 3u);
        } else {
            fail("unsupported address register");
        }
    } else {
        address = b.extract(c_.i32, b.load(b.t_ivec(4), address_register()), 0);
    }
    return b.op(op::IAdd, c_.i32, {address, b.c_int(int(operand.token & 0x7ffu))});
}

Val ShaderCode::Translator::constant_register(Operand operand, unsigned index, bool relative) {
    auto& b = c_.b;
    const auto defined = [&](const std::array<std::uint32_t, 4>& bits) {
        return c_.vec({std::bit_cast<float>(bits[0]), std::bit_cast<float>(bits[1]), std::bit_cast<float>(bits[2]),
                       std::bit_cast<float>(bits[3])});
    };
    if (!relative) {
        if (const auto entry = constants_.find(index); entry != constants_.end()) return defined(entry->second);
        info_.float_constants = std::max(info_.float_constants, index + 1);
        const auto value = links_.block->load(links_.floats, index);
        return legacy_pixel() ? c_.clamp(value, -1, 1) : value;
    }
    // Registers outside the file read as zero.
    const auto count = constant_limit();
    info_.float_constants = count;
    const Id position = b.op(op::Bitcast, c_.u32, {relative_index(operand)});
    const Id inside = b.op(op::ULessThan, c_.boolean, {position, b.c_uint(count)});
    const Id safe = b.ext(glsl::UMin, c_.u32, {position, b.c_uint(count - 1)});
    auto value = c_.select(inside, links_.block->load_at(links_.floats, safe), c_.num(0, 4));
    for (const auto& [number, bits] : constants_) {
        value = c_.select(b.op(op::IEqual, c_.boolean, {position, b.c_uint(number)}), defined(bits), value);
    }
    return value;
}

Val ShaderCode::Translator::source(Operand operand) {
    const auto token = operand.token;
    const bool relative = (token & 0x2000u) != 0;
    check_parameter(token, relative);
    const auto reg = reg_of(token);
    const auto swizzle = swizzle_of(token);
    Val value;
    if (relative) {
        if (reg.file != File::constant || !vertex()) fail("relative addressing requires a vertex constant register");
        value = constant_register(operand, reg.index, true);
    } else if (reg.file == File::constant && reg.index < constant_limit()) {
        value = constant_register(operand, reg.index, false);
    } else if (phased_pixel() && reg.file == File::texture && reg.index < 6) {
        value = coordinate(reg.index);
    } else {
        if (reg == pixel_position) {
            unsigned accessed = 0;
            for (unsigned lane = 0; lane < 4; ++lane) accessed |= 1u << ((swizzle >> (2u * lane)) & 3u);
            if ((accessed & ~pixel_position_mask_) != 0) fail("read from an undeclared PS3 VPOS component");
        } else if (reg == pixel_face) {
            if (!known(reg)) fail("read from an undeclared vFace register");
        } else if (reg.file == File::temporary && reg.index < temporary_limit()) {
            // Any temporary may be read.
        } else if (legacy_pixel() && reg.file == File::texture && known(reg)) {
            // A texture instruction has already populated this register.
        } else if (!std::ranges::any_of(inputs_, [&](const auto& input) { return input.reg == reg; })) {
            if (legacy_pixel() && reg.file == File::input && reg.index < 2) add_attribute(inputs_, {reg, reg.index, 15});
            else fail("read from an unsupported or undeclared register");
        }
        value = c_.load(variable(reg), 4);
        hot_ = hot_ || hot_registers_[slot_of(reg)] || (loops_hot_ && reg.file == File::temporary);
    }
    value = c_.pick(value, swizzle, 4);
    const auto half = [&] { return c_.num(0.5f, 4); };
    const auto one = [&] { return c_.num(1, 4); };
    const auto twice = [&] { return c_.mul(value, c_.num(2)); };
    switch (modifier_of(token)) {
    case 0: return value;
    case 1: return c_.neg(value);
    case 11: return c_.call(glsl::FAbs, value);
    case 12: return c_.neg(c_.call(glsl::FAbs, value));
    default: break;
    }
    if (legacy_pixel()) {
        switch (modifier_of(token)) {
        case 2: return c_.sub(value, half());
        case 3: return c_.sub(half(), value);
        case 4: return c_.sub(twice(), one());
        case 5: return c_.sub(one(), twice());
        case 6: return c_.sub(one(), value);
        default: break;
        }
    }
    if (phased_pixel()) {
        switch (modifier_of(token)) {
        case 7: return twice();
        case 8: return c_.mul(value, c_.num(-2));
        case 9:
        case 10: { // The swizzle already moved the divisor to z.
            const auto z = c_.lane(value, 2);
            return c_.select(c_.compare(op::FOrdEqual, z, c_.num(0)), one(),
                             c_.join({c_.div(c_.xy(value), z), z, c_.w(value)}));
        }
        default: break;
        }
    }
    fail("unsupported source modifier");
}

void ShaderCode::Translator::write(Register reg, unsigned mask, Val value, bool hot) {
    store_masked(slot_of(reg), mask, value);
    auto& state = hot_registers_[slot_of(reg)];
    state = hot || (state && (mask != 15 || in_flow() || predicated_));
}
void ShaderCode::Translator::flush() {
    if (!pending_) return;
    write(pending_->reg, pending_->mask, pending_->value, pending_->hot);
    pending_.reset();
}

// Writes the masked value, honouring the predicate and a preceding coissued instruction.
void ShaderCode::Translator::assign(Register reg, unsigned mask, Val value) {
    if (coissue_) {
        // Both halves of a pair have read the registers as they were before it.
        write(reg, mask, value, hot_);
        flush();
        return;
    }
    if (predicated_) {
        auto& b = c_.b;
        const auto token = predicated_->token;
        const auto swizzle = swizzle_of(token);
        const bool inverted = modifier_of(token) == 13;
        const Id type = b.t_bvec(4);
        const Id flags = b.load(type, predicate_register());
        const Id condition = b.shuffle(type, flags, flags, {swizzle & 3u, (swizzle >> 2) & 3u, (swizzle >> 4) & 3u,
                                                            (swizzle >> 6) & 3u});
        const auto current = c_.load(variable(reg), 4);
        value = {b.op(op::Select, c_.v4, {condition, inverted ? current.id : value.id,
                                          inverted ? value.id : current.id}), 4};
    }
    if (legacy_pixel()) pending_ = Assignment{reg, mask, value, hot_};
    else write(reg, mask, value, hot_);
}

// ---- Declarations

unsigned ShaderCode::Translator::varying_location(unsigned usage, unsigned index) const {
    if (usage == 10 && index < 2) return index;
    // Sixteen locations are all that Vulkan guarantees.
    if (usage == 5 && index < 8) return texcoord_varying + index;
    if (usage == 11 && index == 0) return fog_varying;
    if (usage == 5 && index == 8) return 11;
    if (usage == 3 && index == 0) return 12;
    if (usage == 6 && index == 0) return 13;
    if (usage == 7 && index == 0) return 14;
    if (usage == 10 && index == 2) return 15;
    fail(strf("unsupported varying semantic (usage %u, index %u)", usage, index));
}

void ShaderCode::Translator::add_attribute(std::vector<Attribute>& attributes, Attribute attribute) {
    for (const auto& entry : attributes) {
        if (entry.position == attribute.position && (entry.position || entry.location == attribute.location)) {
            fail("duplicate shader interface location or built-in");
        }
        if (entry.reg == attribute.reg && (entry.components & attribute.components) != 0) {
            fail("overlapping register components in shader declarations");
        }
    }
    attributes.push_back(attribute);
    variable(attribute.reg);
}

void ShaderCode::Translator::declare(Operands operands) {
    const std::uint32_t info = operands[0];
    const std::uint32_t token = operands[1];
    check_parameter(token);
    const auto reg = reg_of(token);
    const auto mask = write_mask(token);
    const auto modifier = (token >> 20) & 15u;
    if ((info & 0x80000000u) == 0 || mask == 0 || (token & 0x0f000000u) != 0 || (modifier & ~6u) != 0) {
        fail("malformed declaration token");
    }
    if (reg.file == File::sampler) {
        const auto type = (info >> 27) & 15u;
        if ((info & 0x87ffffffu) != 0x80000000u || type < 2 || type > 4 || mask != 15 || modifier != 0 ||
            reg.index >= pixel_samplers || vertex()) {
            fail("unsupported sampler declaration");
        }
        if (declared_samplers_ & (1u << reg.index)) fail("duplicate sampler declaration");
        declared_samplers_ |= 1u << reg.index;
        info_.shapes[reg.index] = type == 3 ? ImageKind::cube : type == 4 ? ImageKind::volume : ImageKind::flat;
        return;
    }
    if (reg == pixel_position) {
        if (vertex() || model() != 3 || info != 0x80000000u || modifier != 0 || (mask & ~3u) != 0) {
            fail("invalid PS3 VPOS declaration");
        }
        if (pixel_position_mask_) fail("duplicate PS3 VPOS declaration");
        pixel_position_mask_ = mask;
        variable(reg);
        return;
    }
    if (reg == pixel_face && !vertex() && model() == 3) {
        variable(reg);
        return;
    }
    if ((info & ~0x800f000fu) != 0) fail("invalid semantic declaration bits");
    const auto usage = info & 15u;
    const auto semantic_index = (info >> 16) & 15u;
    const bool centroid = (modifier & 4u) != 0;
    if (vertex() && reg.file == File::input && reg.index < 16 && modifier == 0) {
        add_attribute(inputs_, {reg, usage * 16 + semantic_index, mask, false, false, usage, semantic_index});
    } else if (vertex() && model() == 3 && reg.file == File::output && reg.index < 12 && modifier == 0) {
        const bool position = usage == 0 && semantic_index == 0;
        if (position && mask != 15) fail("POSITION0 output requires all four components");
        const bool point_size = usage == 4 && semantic_index == 0;
        const auto location = position ? 0u : point_size ? no_varying : varying_location(usage, semantic_index);
        add_attribute(outputs_, {reg, location, mask, false, position});
    } else if (!vertex() && model() == 2 && reg.file == File::input && reg.index < 2) {
        add_attribute(inputs_, {reg, reg.index, mask, centroid});
    } else if (!vertex() && model() == 2 && reg.file == File::texture && reg.index < 8) {
        add_attribute(inputs_, {reg, texcoord_varying + reg.index, mask, centroid});
    } else if (!vertex() && model() == 3 && reg.file == File::input && reg.index < 10) {
        add_attribute(inputs_, {reg, varying_location(usage, semantic_index), mask, centroid});
    } else {
        fail("unsupported declaration register or modifier");
    }
}

void ShaderCode::Translator::define(Operands operands) {
    const auto token = operands[0];
    check_parameter(token);
    const auto reg = reg_of(token);
    if (reg.file != File::constant || reg.index >= constant_limit() || (token & 0x0fff0000u) != 0x000f0000u) {
        fail("DEF requires an unmodified constant register");
    }
    const std::array bits{operands[1].token, operands[2].token, operands[3].token, operands[4].token};
    if (!constants_.try_emplace(reg.index, bits).second) fail("duplicate constant definition");
}

void ShaderCode::Translator::select_output(Register reg, unsigned mask) {
    if (reg.file == File::temporary && reg.index < temporary_limit()) {
        if (legacy_pixel() && reg.index == 0) legacy_color_written_ = true;
        return;
    }
    if (vertex() && model() == 3 && reg.file == File::output) {
        unsigned declared = 0;
        for (const auto& output : outputs_) {
            if (output.reg != reg) continue;
            declared |= output.components;
            if (output.position) position_written_ |= mask;
        }
        if ((mask & ~declared) != 0) fail("write to undeclared vertex output components");
        return;
    }
    if (const auto output = std::ranges::find(outputs_, reg, &Attribute::reg); output != outputs_.end()) {
        if (vertex() && output->position) position_written_ |= mask;
        return;
    }
    if (legacy_pixel() && reg.file == File::texture && reg.index < 4) {
        return; // ps_1_1 to ps_1_3 arithmetic may reuse a texture register.
    }
    if (vertex() && model() < 3) {
        if (reg == Register{File::raster, 0}) {
            add_attribute(outputs_, {reg, 0, 15, false, true});
            position_written_ = mask;
            return;
        }
        if (reg.file == File::raster && (reg.index == 1 || reg.index == 2)) {
            add_attribute(outputs_, {reg, reg.index == 1 ? fog_varying : no_varying, 15});
            return;
        }
        if (reg.file == File::color && reg.index < 2) {
            add_attribute(outputs_, {reg, reg.index, 15});
            return;
        }
        if (reg.file == File::output && reg.index < 8) {
            add_attribute(outputs_, {reg, texcoord_varying + reg.index, 15});
            return;
        }
    } else if (!vertex() && model() > 1) {
        if (reg.file == File::target && reg.index < render_targets) {
            add_attribute(outputs_, {reg, reg.index, 15});
            return;
        }
        if (reg == Register{File::depth, 0}) {
            add_attribute(outputs_, {reg, 0, 15, false, true});
            return;
        }
    }
    fail("unsupported writable register");
}

// ---- Textures

Val ShaderCode::Translator::lookup(unsigned stage, Val vector) {
    info_.samplers |= 1u << stage;
    const auto& sampler = links_.samplers[stage];
    const Id type = sampler.kind == ImageKind::cube ? c_.b.t_sampler_cube()
        : sampler.kind == ImageKind::volume ? c_.b.t_sampler3d() : c_.b.t_sampler2d();
    if (sampler.kind == ImageKind::flat) vector = c_.xy(vector);
    if (sampler.kind == ImageKind::flat && links_.fine) {
        return c_.sample_fine(c_.b.load(type, sampler.variable), vector);
    }
    return {c_.b.op(op::ImageSampleImplicitLod, c_.v4, {c_.b.load(type, sampler.variable), vector.id}), 4};
}
Val ShaderCode::Translator::projected(unsigned stage) {
    const auto set = coordinate(stage);
    const auto divisor = links_.samplers[stage].divisor;
    return divisor ? c_.div(c_.xyz(set), c_.lane(set, divisor - 1)) : c_.xyz(set);
}
Val ShaderCode::Translator::bump(unsigned stage, Val value) {
    info_.bump_stages |= 1u << stage;
    const auto matrix = links_.block->load(links_.bumps[stage], 0);
    return c_.add(c_.mul(c_.xy(matrix), c_.lane(value, 0)), c_.mul(c_.pick(matrix, 0x0e, 2), c_.lane(value, 1)));
}
Val ShaderCode::Translator::luminance(unsigned stage, Val value) {
    const auto factors = links_.block->load(links_.bumps[stage], 1);
    return c_.saturate(c_.add(c_.mul(value, c_.lane(factors, 0)), c_.lane(factors, 1)));
}
void ShaderCode::Translator::store_depth(Val depth) {
    c_.store(variable(legacy_depth), c_.splat(depth, 4));
}

void ShaderCode::Translator::legacy_texture(Opcode opcode, Operands operands) {
    const auto token = operands[0];
    check_parameter(token);
    const auto reg = reg_of(token);
    if (!legacy_pixel() || reg.file != File::texture || reg.index >= 4 || (token & 0x0fff0000u) != 0x000f0000u) {
        fail("legacy texture instruction requires an unmodified t0-t3 destination");
    }
    const auto stage = reg.index;
    if (legacy_texture_writes_ & (1u << stage)) fail("repeated texture instruction for one stage");
    legacy_texture_writes_ |= 1u << stage;
    Val value;
    if (opcode == Opcode::texbem || opcode == Opcode::texbeml) {
        check_parameter(operands[1]);
        const auto offsets = reg_of(operands[1]);
        if (offsets.file != File::texture || offsets.index >= stage || !known(offsets) || !unmodified(operands[1])) {
            fail("TEXBEM requires an earlier initialized, unmodified texture register");
        }
        const auto texel = c_.load(variable(offsets), 4);
        value = lookup(stage, c_.add(projected(stage), c_.join({bump(stage, texel), c_.num(0)})));
        if (opcode == Opcode::texbeml) value = c_.mul(value, luminance(stage, c_.lane(texel, 2)));
    } else if (legacy_dependent_texture(opcode) || other_legacy_texture(opcode)) {
        const bool matrix_end = texture_matrix_end(opcode);
        const bool matrix_depth = opcode == Opcode::texm3x2depth;
        const bool matrix_3x2 = opcode == Opcode::texm3x2pad || opcode == Opcode::texm3x2tex || matrix_depth;
        const bool dot_product = matrix_3x2 || opcode == Opcode::texm3x3pad || matrix_end ||
                                 opcode == Opcode::texdp3 || opcode == Opcode::texdp3tex;
        if (matrix_depth && minor_version() != 3) fail("TEXM3X2DEPTH requires pixel shader model 1.3");
        if (minor_version() < 2 && (opcode == Opcode::texdp3 || opcode == Opcode::texdp3tex ||
                                    opcode == Opcode::texm3x3 || opcode == Opcode::texreg2rgb)) {
            fail("texture instruction requires pixel shader model 1.2 or 1.3");
        }
        const auto source_token = operands[1];
        check_parameter(source_token);
        const auto from = reg_of(source_token);
        const auto source_modifier = modifier_of(source_token);
        if (from.file != File::texture || from.index >= stage || !known(from) ||
            swizzle_of(source_token) != identity_swizzle ||
            (source_modifier != 0 && !(dot_product && source_modifier == 4))) {
            fail("dependent texture instruction requires an earlier initialized, unswizzled texture register");
        }
        if (dot_product) {
            const auto row = c_.dot(c_.xyz(coordinate(stage)), c_.xyz(source(source_token)));
            auto& matrix = legacy_matrix_;
            switch (opcode) {
            case Opcode::texm3x2pad:
                matrix.emplace(LegacyMatrix{opcode, stage, from, row});
                return;
            case Opcode::texm3x3pad:
                if (!matrix) {
                    matrix.emplace(LegacyMatrix{opcode, stage, from, row});
                } else {
                    if (matrix->first_row + 1 != stage || matrix->source != from) {
                        fail("second TEXM3X3PAD requires an adjacent destination and matching source");
                    }
                    matrix->second_row = true;
                    matrix->v = row;
                }
                return;
            case Opcode::texm3x3:
            case Opcode::texm3x3tex:
            case Opcode::texm3x3spec:
            case Opcode::texm3x3vspec: {
                if (!matrix || !matrix->second_row || matrix->first_row + 2 != stage || matrix->source != from) {
                    fail("TEXM3X3 requires two preceding TEXM3X3PAD instructions with adjacent destinations and "
                         "matching source");
                }
                const auto first = matrix->first_row;
                const auto normal = c_.join({matrix->u, matrix->v, row});
                matrix.reset();
                if (opcode == Opcode::texm3x3) {
                    value = c_.join({normal, c_.num(1)});
                    break;
                }
                auto vector = normal;
                if (opcode != Opcode::texm3x3tex) {
                    const auto eye = opcode == Opcode::texm3x3spec ? c_.xyz(source(operands[2]))
                        : c_.join({c_.w(coordinate(first)), c_.w(coordinate(first + 1)), c_.w(coordinate(first + 2))});
                    const auto squared = c_.dot(normal, normal);
                    const auto scale = c_.div(c_.mul(c_.num(2), c_.dot(normal, eye)), squared);
                    vector = c_.select(c_.compare(op::FOrdEqual, squared, c_.num(0)), c_.neg(eye),
                                       c_.sub(c_.mul(normal, scale), eye));
                }
                value = lookup(stage, vector);
                break;
            }
            case Opcode::texm3x2tex:
            case Opcode::texm3x2depth: {
                if (!matrix || matrix->first_row + 1 != stage || matrix->source != from) {
                    fail("TEXM3X2TEX or TEXM3X2DEPTH requires a preceding TEXM3X2PAD with adjacent destination and "
                         "matching source");
                }
                const auto u = matrix->u;
                matrix.reset();
                if (matrix_depth) {
                    store_depth(c_.select(c_.compare(op::FOrdEqual, row, c_.num(0)), c_.num(1),
                                          c_.saturate(c_.div(u, row))));
                    return;
                }
                value = lookup(stage, c_.join({u, row, c_.num(0)}));
                break;
            }
            case Opcode::texdp3tex: value = lookup(stage, c_.join({row, c_.num(0), c_.num(0)})); break;
            default: value = c_.splat(row, 4); break;
            }
        } else {
            const auto texel = c_.load(variable(from), 4);
            const auto swizzle = opcode == Opcode::texreg2rgb ? identity_swizzle
                : opcode == Opcode::texreg2gb ? 0x29u : 0x03u; // yzz, wxx
            value = lookup(stage, c_.pick(texel, swizzle, 3));
        }
    } else if (opcode == Opcode::texcoord) {
        value = c_.join({c_.saturate(c_.xyz(coordinate(stage))), c_.num(1)});
    } else {
        value = lookup(stage, projected(stage));
    }
    write(reg, 15, value, false);
}

void ShaderCode::Translator::texture_kill(std::uint32_t token) {
    if (vertex()) fail("TEXKILL requires a pixel shader");
    check_parameter(token);
    auto mask = write_mask(token);
    if (mask == 0 || (token & 0x0ff00000u) != 0) fail("TEXKILL requires a nonzero mask and no modifiers");
    if (model() < 3 && mask != 15) fail("TEXKILL requires a full write mask before shader model 3");
    const auto reg = reg_of(token);
    Val value;
    if (phased_pixel()) {
        if (reg.file == File::texture && reg.index < 6) value = coordinate(reg.index);
        else if (reg.file == File::temporary && reg.index < temporary_limit()) value = c_.load(variable(reg), 4);
        else fail("TEXKILL requires a temporary or texture register");
        mask = 7;
    } else if (legacy_pixel()) {
        if (reg.file != File::texture || reg.index >= 4) fail("Legacy TEXKILL requires a texture coordinate register");
        if (legacy_texture_writes_ & (1u << reg.index)) fail("repeated texture instruction for one stage");
        legacy_texture_writes_ |= 1u << reg.index;
        value = coordinate(reg.index);
        mask = 7; // ps_1_1 to ps_1_3 check the interpolated xyz even when the texture register has been written.
    } else {
        if (reg.file != File::temporary || reg.index >= temporary_limit()) {
            if (reg.file != (model() == 2 ? File::texture : File::input)) {
                fail("TEXKILL requires a temporary or input register");
            }
            unsigned declared = 0;
            for (const auto& input : inputs_) {
                if (input.reg == reg) declared |= input.components;
            }
            if ((declared & mask) != mask) fail("TEXKILL reads an undeclared input component");
        }
        value = c_.load(variable(reg), 4);
    }
    Id condition = 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
        if (!(mask & (1u << lane))) continue;
        const Id below = c_.compare(op::FOrdLessThan, c_.lane(value, lane), c_.num(0));
        condition = condition ? c_.b.op(op::LogicalOr, c_.boolean, {condition, below}) : below;
    }
    c_.b.kill_if(condition);
}

void ShaderCode::Translator::phased_texture(Opcode opcode, Operands operands) {
    const auto token = operands[0];
    check_parameter(token);
    const auto reg = reg_of(token);
    if (reg.file != File::temporary || reg.index >= temporary_limit() || write_mask(token) == 0) {
        fail("PS 1.4 texture instructions require a temporary destination");
    }
    if (opcode == Opcode::texdepth) {
        const auto value = c_.load(variable(reg), 4);
        const auto y = c_.lane(value, 1);
        store_depth(c_.select(c_.compare(op::FOrdEqual, y, c_.num(0)), c_.num(1),
                              c_.saturate(c_.div(c_.lane(value, 0), y))));
        return;
    }
    Val value;
    if (opcode == Opcode::bem) {
        const auto base = source(operands[1]);
        value = c_.join({c_.add(c_.xy(base), bump(reg.index, source(operands[2]))), c_.num(0), c_.num(0)});
    } else if (opcode == Opcode::texcoord) {
        value = source(operands[1]);
    } else {
        value = lookup(reg.index, c_.xyz(source(operands[1])));
        hot_ = false;
    }
    select_output(reg, write_mask(token));
    assign(reg, write_mask(token), value);
}

Val ShaderCode::Translator::texture(Opcode opcode, TextureControl control, Operands operands) {
    const bool explicit_lod = opcode == Opcode::texldl;
    if (opcode == Opcode::texldd && (vertex() || (model() != 3 && minor_version() != 1))) {
        fail("TEXLDD requires pixel shader model 3");
    }
    if (vertex()) {
        fail(explicit_lod && model() == 3 ? "vertex texture sampling is unsupported"
                                          : "texture opcode is unavailable for this shader stage or model");
    }
    if (explicit_lod && model() != 3) fail("texture opcode is unavailable for this shader stage or model");
    const auto destination = operands[0].token;
    const auto coordinate_token = operands[1].token;
    const auto sampler_token = operands[2].token;
    if (model() == 2 && control != TextureControl::none) {
        if (reg_of(destination).file != File::temporary || write_mask(destination) != 15) {
            fail("PS 2 projected or biased sampling requires a full temporary destination");
        }
        const auto file = reg_of(coordinate_token).file;
        if ((file != File::texture && file != File::temporary) || !unmodified(coordinate_token)) {
            fail("PS 2 projected or biased sampling requires unmodified t# or r# coordinates");
        }
    }
    const auto sampler = reg_of(sampler_token);
    check_parameter(sampler_token);
    if (sampler.file != File::sampler || sampler.index >= pixel_samplers ||
        !(declared_samplers_ & (1u << sampler.index)) || modifier_of(sampler_token) != 0 ||
        (model() == 2 && swizzle_of(sampler_token) != identity_swizzle)) {
        fail("TEXLD requires a declared sampler with supported modifiers");
    }
    info_.samplers |= 1u << sampler.index;
    const auto shape = info_.shapes[sampler.index];
    const auto width = shape == ImageKind::flat ? 2u : 3u;
    auto& b = c_.b;
    const Id type = shape == ImageKind::cube ? b.t_sampler_cube() : shape == ImageKind::volume ? b.t_sampler3d()
                                                                                                : b.t_sampler2d();
    const auto coordinates = source(operands[1]);
    auto vector = c_.pick(coordinates, identity_swizzle, width);
    constexpr Id bias = 1, lod = 2, gradients = 4; // Image operand bits.
    Id result = 0;
    if (opcode == Opcode::texldd) {
        const auto x = c_.pick(source(operands[3]), identity_swizzle, width);
        const auto y = c_.pick(source(operands[4]), identity_swizzle, width);
        const Id image = b.load(type, links_.samplers[sampler.index].variable);
        result = b.op(op::ImageSampleExplicitLod, c_.v4, {image, vector.id, gradients, x.id, y.id});
    } else {
        const Id image = b.load(type, links_.samplers[sampler.index].variable);
        if (explicit_lod) {
            result = b.op(op::ImageSampleExplicitLod, c_.v4, {image, vector.id, lod, c_.w(coordinates).id});
        } else if (control == TextureControl::bias) {
            result = b.op(op::ImageSampleImplicitLod, c_.v4, {image, vector.id, bias, c_.w(coordinates).id});
        } else if (control == TextureControl::project && shape == ImageKind::flat) {
            const auto divided = c_.pick(coordinates, 0x34, 3); // xyw
            result = b.op(op::ImageSampleProjImplicitLod, c_.v4, {image, divided.id});
        } else {
            if (control == TextureControl::project && shape == ImageKind::volume) {
                vector = c_.div(vector, c_.w(coordinates));
            }
            result = b.op(op::ImageSampleImplicitLod, c_.v4, {image, vector.id});
        }
    }
    hot_ = false;
    return c_.pick({result, 4}, swizzle_of(sampler_token), 4);
}

// ---- Flow control

Id ShaderCode::Translator::comparison(unsigned control, Val left, Val right) const {
    constexpr std::array<std::uint16_t, 7> operators{0, op::FOrdGreaterThan, op::FOrdEqual, op::FOrdGreaterThanEqual,
                                                     op::FOrdLessThan, op::FUnordNotEqual, op::FOrdLessThanEqual};
    if (control == 0 || control >= operators.size()) fail("invalid comparison");
    return c_.compare(operators[control], left, right);
}

Id ShaderCode::Translator::boolean(Operand operand) {
    auto& b = c_.b;
    const auto token = operand.token;
    check_parameter(token);
    const auto reg = reg_of(token);
    const auto modifier = modifier_of(token);
    if (modifier != 0 && modifier != 13) fail("unsupported boolean source modifier");
    Id value = 0;
    if (reg == Register{File::predicate, 0}) {
        value = b.extract(c_.boolean, b.load(b.t_bvec(4), predicate_register()), swizzle_of(token) & 3u);
    } else if (reg.file == File::boolean && reg.index < 16) {
        if (const auto entry = bool_definitions_.find(reg.index); entry != bool_definitions_.end()) {
            value = b.c_bool(entry->second);
        } else {
            info_.bool_constants = true;
            const Id bit = b.op(op::BitwiseAnd, c_.u32, {links_.block->load_bits(links_.bools),
                                                         b.c_uint(1u << reg.index)});
            value = b.op(op::INotEqual, c_.boolean, {bit, b.c_uint(0)});
        }
    } else {
        fail("expected a boolean constant or predicate register");
    }
    return modifier ? b.op(op::LogicalNot, c_.boolean, {value}) : value;
}

Id ShaderCode::Translator::integer(Operand operand, unsigned lane) {
    check_parameter(operand.token);
    const auto reg = reg_of(operand.token);
    if (reg.file != File::integer || reg.index >= 16) fail("expected an integer constant register");
    if (const auto entry = int_definitions_.find(reg.index); entry != int_definitions_.end()) {
        return c_.b.c_int(std::bit_cast<std::int32_t>(entry->second[lane]));
    }
    info_.int_constants = std::max(info_.int_constants, reg.index + 1);
    return links_.block->load_int(links_.ints, reg.index, lane);
}

Id ShaderCode::Translator::function(unsigned label) {
    auto& id = functions_[label];
    if (!id) id = c_.b.id();
    return id;
}

void ShaderCode::Translator::close_block(std::initializer_list<Opcode> openers) {
    if (open_blocks_.empty() || std::ranges::find(openers, open_blocks_.back()) == openers.end()) {
        fail("unbalanced flow control");
    }
    open_blocks_.pop_back();
}

bool ShaderCode::Translator::flow_control(Opcode opcode, unsigned control, Operands operands) {
    auto& b = c_.b;
    const auto label = [&](Operand operand) {
        check_parameter(operand.token);
        const auto reg = reg_of(operand.token);
        if (reg.file != File::label) fail("expected a label");
        return reg.index;
    };
    const auto compare = [&] {
        const auto left = source(operands[0]);
        return comparison(control, c_.lane(left, 0), c_.lane(source(operands[1]), 0));
    };
    switch (opcode) {
    case Opcode::if_:
    case Opcode::ifc:
        b.begin_if(opcode == Opcode::if_ ? boolean(operands[0]) : compare());
        open_blocks_.push_back(opcode);
        return true;
    case Opcode::else_:
        close_block({Opcode::if_, Opcode::ifc});
        b.begin_else();
        open_blocks_.push_back(opcode);
        return true;
    case Opcode::endif:
        close_block({Opcode::if_, Opcode::ifc, Opcode::else_});
        b.end_if();
        return true;
    case Opcode::rep:
    case Opcode::loop: {
        const bool indexed = opcode == Opcode::loop;
        LoopState state{};
        if (indexed) {
            check_parameter(operands[0].token);
            if (reg_of(operands[0].token) != Register{File::loop, 0}) fail("LOOP requires aL");
            state.saved = b.load(c_.i32, loop_register());
            state.step = integer(operands[1], 2);
            b.store(loop_register(), integer(operands[1], 1));
        }
        const Id limit = b.ext(glsl::SClamp, c_.i32, {integer(operands[indexed], 0), b.c_int(0), b.c_int(255)});
        state.counter = b.var(spv::Storage::Private, c_.i32, b.c_int(0));
        b.store(state.counter, b.c_int(0));
        b.begin_loop();
        b.loop_while(b.op(op::SLessThan, c_.boolean, {b.load(c_.i32, state.counter), limit}));
        loops_.push_back(state);
        open_blocks_.push_back(opcode);
        return true;
    }
    case Opcode::endrep:
    case Opcode::endloop: {
        close_block({opcode == Opcode::endrep ? Opcode::rep : Opcode::loop});
        const auto state = loops_.back();
        loops_.pop_back();
        b.loop_next();
        const auto advance = [&](Id variable, Id step) {
            b.store(variable, b.op(op::IAdd, c_.i32, {b.load(c_.i32, variable), step}));
        };
        advance(state.counter, b.c_int(1));
        if (opcode == Opcode::endloop) advance(loop_register(), state.step);
        b.end_loop();
        if (opcode == Opcode::endloop) b.store(loop_register(), state.saved);
        return true;
    }
    case Opcode::break_:
    case Opcode::breakc:
    case Opcode::breakp:
        if (loops_.empty()) fail("break outside a loop");
        if (opcode == Opcode::break_) {
            b.break_loop();
        } else {
            b.begin_if(opcode == Opcode::breakp ? boolean(operands[0]) : compare());
            b.break_loop();
            b.end_if();
        }
        return true;
    case Opcode::call:
    case Opcode::callnz: {
        const auto target = label(operands[0]);
        called_labels_.insert(target);
        if (opcode == Opcode::callnz) b.begin_if(boolean(operands[1]));
        b.call(function(target));
        if (opcode == Opcode::callnz) b.end_if();
        return true;
    }
    case Opcode::ret: b.leave(); return true;
    case Opcode::label: {
        const auto target = label(operands[0]);
        if (!open_blocks_.empty() || !labels_.insert(target).second) fail("misplaced or duplicate label");
        b.end_function();
        b.begin_function(function(target));
        return true;
    }
    case Opcode::setp: {
        const auto token = operands[0].token;
        check_parameter(token);
        const auto mask = write_mask(token);
        if (reg_of(token) != Register{File::predicate, 0} || mask == 0) fail("SETP requires p0");
        const auto left = source(operands[1]);
        Id flags = comparison(control, left, source(operands[2]));
        const Id type = b.t_bvec(4);
        if (mask != 15) {
            const auto at = [&](unsigned lane) { return mask & (1u << lane) ? 4 + lane : lane; };
            flags = b.shuffle(type, b.load(type, predicate_register()), flags, {at(0), at(1), at(2), at(3)});
        }
        b.store(predicate_register(), flags);
        return true;
    }
    default: return false;
    }
}

// ---- Arithmetic

Val ShaderCode::Translator::reciprocal(Val x) {
    hot_ = true;
    return c_.select(c_.compare(op::FOrdEqual, x, c_.num(0)), c_.num(float_max), finite(c_.div(c_.num(1), x)));
}
Val ShaderCode::Translator::reciprocal_root(Val x) {
    hot_ = true;
    const auto root = c_.call(glsl::NMin, c_.inverse_sqrt(c_.call(glsl::FAbs, x)), c_.num(float_max));
    return c_.select(c_.compare(op::FOrdEqual, x, c_.num(0)), c_.num(float_max), root);
}
Val ShaderCode::Translator::logarithm(Val x) {
    hot_ = true;
    const auto magnitude = c_.call(glsl::FAbs, x);
    return c_.select(c_.compare(op::FOrdEqual, magnitude, c_.num(0)), c_.num(-float_max),
                     finite(c_.call(glsl::Log2, magnitude)));
}

Val ShaderCode::Translator::expression(Opcode opcode, Operands args) {
    auto& b = c_.b;
    const auto a = source(args[0]);
    const auto x = [&](Val v) { return c_.lane(v, 0); };
    const auto cold = [&](Val v) {
        hot_ = false;
        return v;
    };
    if (opcode == Opcode::sgn) { // The two scratch operands have undefined contents afterwards.
        return cold(c_.call(glsl::FSign, a));
    }
    if (opcode >= Opcode::m4x4 && opcode <= Opcode::m3x2) {
        if (!vertex() || reg_of(args[1]).file != File::constant || !unmodified(args[1])) {
            fail("matrix instructions require an unmodified vertex constant register");
        }
        const auto width = opcode == Opcode::m4x4 || opcode == Opcode::m4x3 ? 4u : 3u;
        const auto rows = opcode == Opcode::m4x4 || opcode == Opcode::m3x4 ? 4u : opcode == Opcode::m3x2 ? 2u : 3u;
        const auto vector = c_.pick(a, identity_swizzle, width);
        std::array<Val, 4> result;
        for (unsigned row = 0; row < 4; ++row) {
            result[row] = row < rows ? dot(vector, c_.pick(source(args[1].offset(row)), identity_swizzle, width))
                                     : c_.num(0);
        }
        return c_.join({result[0], result[1], result[2], result[3]});
    }
    if (args.size() == 1) {
        switch (opcode) {
        case Opcode::mov: return a;
        case Opcode::abs: return c_.call(glsl::FAbs, a);
        case Opcode::frc: return cold(c_.call(glsl::Fract, a));
        case Opcode::rcp: return c_.splat(reciprocal(x(a)), 4);
        case Opcode::rsq: return c_.splat(reciprocal_root(x(a)), 4);
        case Opcode::expp:
            if (model() == 1) {
                const auto value = x(a);
                hot_ = true;
                return c_.join({exponential(c_.call(glsl::Floor, value)), c_.call(glsl::Fract, value),
                                exponential(value), c_.num(1)});
            }
            [[fallthrough]];
        case Opcode::exp: hot_ = true; return c_.splat(exponential(x(a)), 4);
        case Opcode::dsx: return {b.op(op::DPdx, c_.v4, {a.id}), 4};
        case Opcode::dsy: return {b.op(op::DPdy, c_.v4, {a.id}), 4};
        case Opcode::logp:
            if (model() == 1) {
                // The exponent and significand, with the finite value of log for zero.
                const auto value = x(a);
                const auto log = logarithm(value);
                const Id bits = b.op(op::BitwiseAnd, c_.u32,
                                     {b.op(op::Bitcast, c_.u32, {value.id}), b.c_uint(0x7fffffff)});
                const Id exponent = b.op(op::ISub, c_.i32,
                                         {b.op(op::Bitcast, c_.i32,
                                               {b.op(op::ShiftRightLogical, c_.u32, {bits, b.c_uint(23)})}),
                                          b.c_int(127)});
                const Id significand = b.op(op::BitwiseOr, c_.u32,
                                            {b.op(op::BitwiseAnd, c_.u32, {bits, b.c_uint(0x007fffff)}),
                                             b.c_uint(0x3f800000)});
                const Id zero = b.op(op::IEqual, c_.boolean, {bits, b.c_uint(0)});
                return c_.join({c_.select(zero, log, {b.op(op::ConvertSToF, c_.f, {exponent}), 1}),
                                {b.op(op::Bitcast, c_.f, {significand}), 1}, log, c_.num(1)});
            }
            [[fallthrough]];
        case Opcode::log: return c_.splat(logarithm(x(a)), 4);
        case Opcode::lit: {
            const auto zero = c_.num(0);
            const auto y = c_.lane(a, 1);
            const auto exponent = c_.clamp(c_.w(a), -127.99609375f, 127.99609375f);
            const Id lit = c_.compare(op::FOrdGreaterThan, x(a), zero);
            const Id shines = b.op(op::LogicalAnd, c_.boolean, {lit, c_.compare(op::FOrdGreaterThan, y, zero)});
            const auto power = c_.call(glsl::NMin, c_.call(glsl::Pow, y, exponent), c_.num(float_max));
            hot_ = true;
            return c_.join({c_.num(1), c_.select(lit, x(a), zero), c_.select(shines, power, zero), c_.num(1)});
        }
        case Opcode::nrm: {
            const auto squared = dot(c_.xyz(a), c_.xyz(a));
            const auto scale = c_.select(c_.compare(op::FOrdEqual, squared, c_.num(0)), c_.num(float_max),
                                         c_.inverse_sqrt(squared));
            return mul(a, scale);
        }
        case Opcode::sincos:
            return cold(c_.join({c_.call(glsl::Cos, x(a)), c_.call(glsl::Sin, x(a)), c_.num(0), c_.num(0)}));
        default: fail("unsupported unary arithmetic opcode");
        }
    }
    const auto second = source(args[1]);
    if (args.size() == 3) {
        const auto third = source(args[2]);
        const auto choose = [&](std::uint16_t compare, float limit) {
            const Id yes = c_.compare(compare, a, c_.num(limit, 4));
            return Val{b.op(op::Select, c_.v4, {yes, second.id, third.id}), 4};
        };
        switch (opcode) {
        case Opcode::mad: return c_.add(mul(a, second), third);
        case Opcode::lrp:
            return hot_ ? c_.add(mul(a, c_.sub(second, third)), third) : c_.mix(third, second, a);
        case Opcode::cnd:
            if (phased_pixel()) return choose(op::FOrdGreaterThan, 0.5f);
            return c_.select(c_.compare(op::FOrdGreaterThan, c_.w(a), c_.num(0.5f)), second, third);
        case Opcode::cmp: return choose(op::FOrdGreaterThanEqual, 0);
        case Opcode::sincos: {
            // The Taylor series with the coefficients that the two constants hold.
            const auto angle = x(a);
            const auto squared = c_.splat(c_.mul(angle, angle), 2);
            const auto fused = [&](Val p, Val q, Val r) { return c_.call(glsl::Fma, p, q, r); };
            auto half = fused(squared, c_.xy(second), c_.pick(second, 0x0b, 2)); // wz
            half = fused(half, squared, c_.xy(third));
            half = fused(half, squared, c_.pick(third, 0x0b, 2));
            half = c_.join({c_.mul(c_.lane(half, 0), angle), c_.lane(half, 1)});
            const auto doubled = c_.mul(c_.mul(half, c_.num(2)), c_.lane(half, 0));
            return cold(c_.join({c_.sub(c_.lane(third, 2), c_.lane(doubled, 0)), c_.lane(doubled, 1), c_.num(0),
                                 c_.num(0)}));
        }
        case Opcode::dp2add:
            if (vertex() || model() < 2) fail("DP2ADD requires pixel shader model 2 or 3");
            if (!has_replicate_swizzle(args[2])) fail("DP2ADD requires a third-source replicate swizzle");
            return c_.splat(c_.add(dot(c_.xy(a), c_.xy(second)), x(third)), 4);
        default: fail("unsupported ternary arithmetic opcode");
        }
    }
    const auto either = [&](std::uint16_t compare) {
        return cold({b.op(op::Select, c_.v4, {c_.compare(compare, a, second), c_.num(1, 4).id, c_.num(0, 4).id}), 4});
    };
    switch (opcode) {
    case Opcode::add: return c_.add(a, second);
    case Opcode::sub: return c_.sub(a, second);
    case Opcode::mul: return mul(a, second);
    case Opcode::dp3: return c_.splat(dot(c_.xyz(a), c_.xyz(second)), 4);
    case Opcode::dp4: return c_.splat(dot(a, second), 4);
    case Opcode::crs: {
        const auto left = mul(c_.pick(a, 0x09, 3), c_.pick(second, 0x12, 3)); // yzx, zxy
        return c_.join({c_.sub(left, mul(c_.pick(a, 0x12, 3), c_.pick(second, 0x09, 3))), c_.num(0)});
    }
    case Opcode::pow: {
        const auto power = mul(x(second), logarithm(x(a)));
        return c_.splat(exponential(power), 4);
    }
    case Opcode::dst:
        return c_.join({c_.num(1), mul(c_.lane(a, 1), c_.lane(second, 1)), c_.lane(a, 2), c_.w(second)});
    case Opcode::min: return c_.call(glsl::FMin, a, second);
    case Opcode::max: return c_.call(glsl::FMax, a, second);
    case Opcode::slt: return either(op::FOrdLessThan);
    case Opcode::sge: return either(op::FOrdGreaterThanEqual);
    default: fail("unsupported binary arithmetic opcode");
    }
}

std::size_t ShaderCode::Translator::arity(Opcode opcode) const {
    switch (opcode) {
    case Opcode::nop: case Opcode::ret: case Opcode::else_: case Opcode::endif: case Opcode::endrep:
    case Opcode::endloop: case Opcode::break_: case Opcode::phase:
        return 0;
    case Opcode::call: case Opcode::label: case Opcode::if_: case Opcode::rep: case Opcode::breakp:
    case Opcode::texdepth: case Opcode::texkill:
        return 1;
    case Opcode::texcoord: return phased_pixel() ? 2 : 1;
    case Opcode::texld: return phased_pixel() ? 2 : legacy_pixel() ? 1 : 3;
    case Opcode::sincos: return model() == 2 ? 4 : 2;
    case Opcode::callnz: case Opcode::loop: case Opcode::ifc: case Opcode::breakc: case Opcode::mova:
    case Opcode::defb: case Opcode::texbem: case Opcode::texbeml: case Opcode::texm3x3tex:
    case Opcode::texm3x3vspec: case Opcode::texreg2rgb:
    case Opcode::mov: case Opcode::rcp: case Opcode::rsq: case Opcode::abs: case Opcode::frc: case Opcode::dcl:
    case Opcode::nrm: case Opcode::exp: case Opcode::log: case Opcode::expp: case Opcode::logp:
    case Opcode::lit: case Opcode::dsx: case Opcode::dsy: case Opcode::texreg2ar: case Opcode::texreg2gb:
    case Opcode::texdp3: case Opcode::texdp3tex: case Opcode::texm3x2pad: case Opcode::texm3x2tex:
    case Opcode::texm3x2depth: case Opcode::texm3x3pad: case Opcode::texm3x3:
        return 2;
    case Opcode::setp: case Opcode::texm3x3spec: case Opcode::bem:
    case Opcode::add: case Opcode::sub: case Opcode::mul: case Opcode::dp3: case Opcode::dp4: case Opcode::min:
    case Opcode::crs: case Opcode::dst: case Opcode::pow: case Opcode::max: case Opcode::slt: case Opcode::sge:
    case Opcode::texldl: case Opcode::m4x4: case Opcode::m4x3: case Opcode::m3x4: case Opcode::m3x3:
    case Opcode::m3x2:
        return 3;
    case Opcode::mad: case Opcode::lrp: case Opcode::cmp: case Opcode::cnd: case Opcode::dp2add: case Opcode::sgn:
        return 4;
    case Opcode::def: case Opcode::defi: case Opcode::texldd: return 5;
    default: fail(strf("unsupported opcode %u", static_cast<unsigned>(opcode)));
    }
}

void ShaderCode::Translator::instruction(Opcode opcode, TextureControl control, Operands operands) {
    hot_ = false;
    if (opcode == Opcode::nop) return;
    if (opcode == Opcode::dcl || opcode == Opcode::def || opcode == Opcode::defb || opcode == Opcode::defi) {
        if (executable_) fail("declaration or DEF follows executable instructions");
        if (legacy_pixel() && opcode == Opcode::dcl) fail("DCL is unavailable in pixel shader model 1");
        if (opcode == Opcode::dcl) return declare(operands);
        if (opcode == Opcode::def) return define(operands);
        check_parameter(operands[0]);
        const auto reg = reg_of(operands[0]);
        const auto file = opcode == Opcode::defb ? File::boolean : File::integer;
        if (reg.file != file || reg.index >= 16) fail("DEFB or DEFI requires a matching constant register");
        const bool inserted = opcode == Opcode::defb
            ? bool_definitions_.try_emplace(reg.index, operands[1].token != 0).second
            : int_definitions_.try_emplace(reg.index, std::array{operands[1].token, operands[2].token,
                                                                 operands[3].token, operands[4].token}).second;
        if (!inserted) fail("duplicate constant definition");
        return;
    }
    executable_ = true;
    if (opcode == Opcode::phase) {
        if (!phased_pixel() || phase_seen_) fail("misplaced PHASE");
        phase_seen_ = true;
        return;
    }
    if (flow_control(opcode, static_cast<unsigned>(control), operands)) {
        if (predicated_) fail("unsupported predicated instruction");
        return;
    }
    const auto token = operands[0];
    if (opcode == Opcode::texkill) {
        if (predicated_) fail("unsupported predicated instruction");
        texture_kill(token);
        return;
    }
    if (phased_pixel() && (opcode == Opcode::texcoord || opcode == Opcode::texld || opcode == Opcode::texdepth ||
                           opcode == Opcode::bem)) {
        phased_texture(opcode, operands);
        return;
    }
    if (other_legacy_texture(opcode) && !legacy_pixel()) fail("texture instruction requires pixel shader model 1");
    if (phased_pixel() && (legacy_dependent_texture(opcode) || other_legacy_texture(opcode))) {
        fail("texture instruction is unavailable in PS 1.4");
    }
    if (opcode == Opcode::texcoord || legacy_dependent_texture(opcode) || other_legacy_texture(opcode) ||
        (opcode == Opcode::texld && legacy_pixel())) {
        legacy_texture(opcode, operands);
        return;
    }
    check_parameter(token);
    const auto mask = write_mask(token);
    const auto modifier = (token >> 20) & 15u;
    const auto shift = modifier_of(token);
    if (mask == 0 || (modifier & ~3u) != 0 ||
        (shift != 0 && (!legacy_pixel() || (shift != 1 && shift != 2 && shift != 15 &&
                                            !(phased_pixel() && (shift == 3 || shift == 13 || shift == 14)))))) {
        fail("invalid destination write mask or unsupported modifier");
    }
    const auto reg = reg_of(token);
    if (vertex() && reg == Register{File::texture, 0}) {
        if ((opcode != Opcode::mova || model() < 2) && (opcode != Opcode::mov || model() > 1)) {
            fail("invalid write to the address register");
        }
        if (predicated_ || modifier != 0) fail("unsupported address register modifier");
        // vs_1_1 rounds down. MOVA rounds to nearest.
        auto& b = c_.b;
        const auto rounded = c_.call(opcode == Opcode::mov ? glsl::Floor : glsl::RoundEven, source(operands[1]));
        const Id type = b.t_ivec(4);
        Id value = b.op(op::ConvertFToS, type, {rounded.id});
        if (mask != 15) {
            const auto at = [&](unsigned lane) { return mask & (1u << lane) ? 4 + lane : lane; };
            value = b.shuffle(type, b.load(type, address_register()), value, {at(0), at(1), at(2), at(3)});
        }
        b.store(address_register(), value);
        return;
    }
    if (opcode == Opcode::mova || opcode == Opcode::texdepth || opcode == Opcode::bem) fail("misplaced instruction");
    if (opcode == Opcode::cnd && !phased_pixel() && (!legacy_pixel() || operands[1] != 0x80ff0000u)) {
        fail("CND requires r0.a in pixel shader model 1.1-1.3");
    }
    if (opcode == Opcode::sgn) {
        if (!vertex() || model() < 2) fail("SGN requires vertex shader model 2 or 3");
        const auto scratch = [this](std::uint32_t parameter) {
            check_parameter(parameter);
            const auto temporary = reg_of(parameter);
            return temporary.file == File::temporary && temporary.index < temporary_limit() && unmodified(parameter);
        };
        if (!scratch(operands[2]) || !scratch(operands[3]) || reg_of(operands[2]) == reg_of(operands[3])) {
            fail("SGN requires two different unmodified temporary registers for scratch");
        }
    }
    if (opcode == Opcode::exp || opcode == Opcode::log) {
        if (legacy_pixel()) fail("EXP and LOG require a vertex shader or pixel shader model 2 or 3");
        if (!has_replicate_swizzle(operands[1])) fail("EXP and LOG require a source replicate swizzle");
    }
    if (opcode == Opcode::expp || opcode == Opcode::logp) {
        if (!vertex()) fail("EXPP and LOGP require a vertex shader");
        if (!has_replicate_swizzle(operands[1])) fail("EXPP and LOGP require a source replicate swizzle");
    }
    if ((opcode == Opcode::dst || opcode == Opcode::lit) && !vertex()) fail("DST and LIT require a vertex shader");
    if ((opcode == Opcode::dsx || opcode == Opcode::dsy) &&
        (vertex() || (model() != 3 && !(model() == 2 && minor_version() == 1)))) {
        fail("DSX and DSY require pixel shader model 3");
    }
    if (opcode >= Opcode::m4x4 && opcode <= Opcode::m3x2) {
        const auto maximum = opcode == Opcode::m4x4 || opcode == Opcode::m3x4 ? 15u : opcode == Opcode::m3x2 ? 3u : 7u;
        if ((mask & ~maximum) != 0) fail("invalid matrix destination mask");
    }
    if (!vertex() && model() >= 2 && reg == Register{File::depth, 0}) {
        if (mask != 15 || !has_replicate_swizzle(operands[1])) {
            fail("oDepth requires a default write mask and a source replicate swizzle");
        }
        if (model() == 2 && (opcode != Opcode::mov || modifier != 0 || modifier_of(operands[1]) != 0 ||
                             depth_written_)) {
            fail("PS2 oDepth requires a single unmodified MOV");
        }
        depth_written_ = true;
    }
    if (opcode == Opcode::pow) {
        if (model() < 2) fail("POW requires shader model 2 or 3");
        if (!has_replicate_swizzle(operands[1]) || !has_replicate_swizzle(operands[2])) {
            fail("POW requires two source replicate swizzles");
        }
        if (reg.file != File::temporary || reg == reg_of(operands[2])) {
            fail("POW requires a temporary destination distinct from the exponent");
        }
    }
    if (opcode == Opcode::sincos) {
        if (model() < 2) fail("SINCOS requires shader model 2 or 3");
        if (reg.file != File::temporary || (mask & ~3u) != 0) {
            fail("SINCOS requires a temporary destination with mask .x, .y or .xy");
        }
        if (!has_replicate_swizzle(operands[1])) fail("SINCOS requires an angle replicate swizzle");
        if (model() == 2) {
            if (reg == reg_of(operands[1])) fail("SM2 SINCOS requires a destination distinct from the angle");
            const auto first = reg_of(operands[2]);
            const auto other = reg_of(operands[3]);
            if (first.file != File::constant || other.file != File::constant || first == other ||
                !unmodified(operands[2]) || !unmodified(operands[3])) {
                fail("SM2 SINCOS requires two different unmodified constant registers");
            }
        }
    }
    if (opcode == Opcode::crs || opcode == Opcode::nrm) {
        if (model() < 2) fail("CRS and NRM require shader model 2 or 3");
        if (reg.file != File::temporary || reg == reg_of(operands[1]) ||
            (opcode == Opcode::crs && reg == reg_of(operands[2]))) {
            fail("CRS and NRM require a temporary destination distinct from its sources");
        }
    }
    if (opcode == Opcode::crs && ((mask & 8u) || swizzle_of(operands[1]) != identity_swizzle ||
                                  swizzle_of(operands[2]) != identity_swizzle)) {
        fail("CRS requires an XYZ write mask and identity source swizzles");
    }
    select_output(reg, mask);
    auto value = opcode == Opcode::texld || opcode == Opcode::texldd || opcode == Opcode::texldl
        ? texture(opcode, control, operands) : expression(opcode, operands.subspan(1));
    if (opcode == Opcode::nrm && (mask & 8u)) hot_ = true; // Only xyz are bounded.
    if (shift) {
        constexpr std::array<float, 16> scales{1, 2, 4, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.125f, 0.25f, 0.5f};
        value = c_.mul(value, c_.num(scales[shift]));
    }
    if (modifier & 1u) {
        value = c_.saturate(value);
        hot_ = false;
    }
    assign(reg, mask, value);
}

// ---- The token stream

void ShaderCode::Translator::parse_header() {
    if (words_.empty() || words_.size() > max_shader_words) fail("invalid shader token count");
    const auto version = words_.front();
    const auto kind = version >> 16;
    info_.model = (version >> 8) & 0xffu;
    info_.stage = kind == 0xfffe ? ProgramStage::vertex : ProgramStage::pixel;
    info_.minor = version & 0xffu;
    const bool modern = (model() == 2 && minor_version() <= 1) || (model() == 3 && minor_version() == 0);
    const bool legacy = model() == 1 && minor_version() >= 1 && minor_version() <= (vertex() ? 1u : 4u);
    if ((kind != 0xfffe && kind != 0xffff) || (!modern && !legacy)) {
        fail("expected a vertex shader of model 1.1, 2.0, 2.x or 3.0 or a pixel shader of model 1.1-1.4, 2.0, 2.x or "
             "3.0");
    }
}

// Whether the shader has loops or subroutines, and an instruction with huge results.
bool ShaderCode::Translator::scan_loops() const {
    if (model() < 2) return false;
    bool repeats = false;
    bool huge = false;
    for (std::size_t cursor = 1; cursor < words_.size();) {
        const auto token = words_[cursor];
        const auto opcode = static_cast<Opcode>(token & 0xffffu);
        if (opcode == Opcode::end) break;
        repeats = repeats || opcode == Opcode::rep || opcode == Opcode::loop || opcode == Opcode::label;
        huge = huge || makes_huge(opcode);
        cursor += 1 + (opcode == Opcode::comment ? (token >> 16) & 0x7fffu : (token >> 24) & 15u);
    }
    return repeats && huge;
}

void ShaderCode::Translator::parse_instructions() {
    for (std::size_t cursor = 1; cursor < words_.size();) {
        offset_ = cursor;
        const auto token = words_[cursor++];
        const auto opcode = static_cast<Opcode>(token & 0xffffu);
        if (opcode == Opcode::end) {
            flush();
            if (legacy_matrix_) fail("incomplete texture matrix sequence");
            if (token != 0xffffu || cursor != words_.size()) fail("malformed END or trailing tokens");
            if (legacy_pixel() && legacy_color_written_) {
                add_attribute(outputs_, {Register{File::temporary, 0}, 0, 15});
            }
            if ((vertex() && position_written_ == 0) || (!vertex() && outputs_.empty() && !known(legacy_depth))) {
                fail("missing shader output");
            }
            if (!open_blocks_.empty()) fail("unbalanced flow control");
            if (!std::ranges::includes(labels_, called_labels_)) fail("call to an undefined label");
            return;
        }
        if (opcode == Opcode::comment) {
            const auto count = (token >> 16) & 0x7fffu;
            if ((token & 0x80000000u) != 0 || count > words_.size() - cursor) fail("malformed COMMENT payload");
            cursor += count;
            continue;
        }
        if (legacy_matrix_) {
            if (legacy_matrix_->pad == Opcode::texm3x2pad
                    ? opcode != Opcode::texm3x2tex && opcode != Opcode::texm3x2depth
                    : legacy_matrix_->second_row ? !texture_matrix_end(opcode) : opcode != Opcode::texm3x3pad) {
                fail("incomplete texture matrix sequence");
            }
        }
        const bool predicated = model() > 1 && (token & 0x10000000u) != 0;
        coissue_ = legacy_pixel() && (token & 0x40000000u) != 0;
        if ((token & 0xf0000000u & ~(predicated ? 0x10000000u : 0u) & ~(coissue_ ? 0x40000000u : 0u)) != 0) {
            fail("unsupported predication or coissue");
        }
        if (coissue_ && !pending_) fail("coissue without a preceding arithmetic instruction");
        if (!coissue_) flush();
        const auto control = static_cast<TextureControl>((token >> 16) & 0xffu);
        const bool compares = opcode == Opcode::ifc || opcode == Opcode::breakc || opcode == Opcode::setp;
        if (control != TextureControl::none && !compares &&
            (opcode != Opcode::texld || vertex() || legacy_pixel() ||
             (control != TextureControl::project && control != TextureControl::bias))) {
            fail("unsupported opcode control");
        }
        const auto count = arity(opcode);
        const bool literal = opcode == Opcode::def || opcode == Opcode::defi || opcode == Opcode::defb ||
                             opcode == Opcode::dcl;
        const std::size_t length = (token >> 24) & 15u;
        if ((model() == 1 || literal) && length != (model() == 1 ? 0 : count)) fail("incorrect instruction length");
        operands_.clear();
        predicated_.reset();
        const auto first = cursor;
        const auto expected = count + (predicated ? 1u : 0u);
        while (operands_.size() < expected) {
            if (cursor >= words_.size()) fail("truncated instruction");
            Operand operand{words_[cursor++], 0};
            if (model() > 1 && !literal && (operand.token & 0x80002000u) == 0x80002000u) {
                if (cursor >= words_.size()) fail("truncated instruction");
                operand.relative = words_[cursor++];
                check_parameter(operand.relative);
            }
            operands_.push_back(operand);
        }
        if (model() > 1 && cursor - first != length) fail("incorrect instruction length");
        if (predicated) { // The predicate follows the destination.
            if (operands_.size() < 2) fail("unsupported predicated instruction");
            predicated_ = operands_[1];
            check_parameter(*predicated_);
            const auto modifier = modifier_of(*predicated_);
            if (reg_of(*predicated_) != Register{File::predicate, 0} || (modifier != 0 && modifier != 13)) {
                fail("unsupported predicate register");
            }
            operands_.erase(operands_.begin() + 1);
        }
        instruction(opcode, control, operands_);
        if (coissue_) flush();
    }
    offset_ = words_.size();
    fail("missing END token");
}

void ShaderCode::Translator::describe() {
    using Role = ShaderVariable::Role;
    for (const auto& input : inputs_) {
        info_.inputs.push_back({vertex() ? Role::attribute : Role::varying, slot_of(input.reg), input.location,
                                input.usage, input.index, input.components, input.centroid});
    }
    for (const auto& output : outputs_) {
        const auto role = output.position ? (vertex() ? Role::position : Role::depth)
            : !vertex() ? Role::color : output.location == no_varying ? Role::point_size : Role::varying;
        info_.outputs.push_back({role, slot_of(output.reg), output.location, 0, 0, output.components, false});
    }
    if (legacy_pixel() && known(legacy_depth)) {
        info_.outputs.push_back({Role::depth, slot_of(legacy_depth), 0, 0, 0, 1, false});
    }
}

void ShaderCode::Translator::run() {
    auto& b = c_.b;
    if (pixel_position_mask_) {
        // D3D9 pixel centers are integers.
        const Id position = c_.builtin(spv::Storage::Input, c_.v4, spv::builtin::FragCoord);
        c_.store(variable(pixel_position), c_.sub(c_.load(position, 4), c_.num(0.5f, 4)));
    }
    if (known(pixel_face)) {
        const Id front = c_.builtin(spv::Storage::Input, c_.boolean, spv::builtin::FrontFacing);
        c_.store(variable(pixel_face), c_.select(b.load(c_.boolean, front), c_.num(1, 4), c_.num(-1, 4)));
    }
    b.call(main_);
}

ShaderInfo inspect_shader(std::span<const std::uint32_t> bytecode) {
    // The code is written for a program without limits, and dropped.
    const bool vertex = !bytecode.empty() && (bytecode.front() >> 16) == 0xfffe;
    Code code(vertex ? ProgramStage::vertex : ProgramStage::pixel);
    Uniforms block(code, 0);
    ShaderLinks links;
    links.block = &block;
    links.bools = block.add(Slot::bools, 1, 0, Uniforms::Kind::uints);
    links.ints = block.add(Slot::ints, 16, 0, Uniforms::Kind::ints);
    links.floats = block.add(Slot::floats, 256);
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) links.bumps[stage] = block.add(Slot::bump, 2, stage);
    for (auto& sampler : links.samplers) sampler.variable = code.b.id();
    links.input = [&](std::uint32_t) { return code.num(0, 4); };
    return ShaderCode(code, bytecode, std::move(links)).info();
}

ShaderCode::ShaderCode(Code& code, std::span<const std::uint32_t> bytecode, ShaderLinks links)
    : translator_(std::make_unique<Translator>(code, bytecode, std::move(links))) {}
ShaderCode::~ShaderCode() = default;

const ShaderInfo& ShaderCode::info() const { return translator_->info_; }
void ShaderCode::store(std::uint32_t reg, std::uint32_t mask, Val value) {
    translator_->store_masked(reg, mask, value);
}
Val ShaderCode::load(std::uint32_t reg) { return translator_->load_slot(reg); }
void ShaderCode::run() { translator_->run(); }

} // namespace pirates::d3d9::detail
