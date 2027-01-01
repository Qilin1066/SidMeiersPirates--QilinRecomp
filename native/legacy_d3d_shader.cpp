#include "legacy_shader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <compare>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>

namespace pirates::shader {
namespace {

// Shader model 1–3 token values from the D3D9 wire format. The translator is portable.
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

// Dependent reads that only the extended translation accepts.
constexpr bool extended_texture(Opcode opcode) noexcept {
    return opcode == Opcode::texbem || opcode == Opcode::texbeml || opcode == Opcode::texreg2rgb ||
           (texture_matrix_end(opcode) && opcode != Opcode::texm3x3);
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
    // A position declaration is a Vulkan built-in rather than a location.
    bool position = false;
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
constexpr unsigned point_size_location = 31; // Never used by a varying.
constexpr std::string_view lanes = "xyzw";
constexpr unsigned identity_swizzle = 0xe4;
constexpr std::size_t max_shader_words = 262144;

Register reg_of(std::uint32_t token) {
    return {static_cast<File>(((token >> 28) & 7u) | ((token >> 8) & 0x18u)), token & 0x7ffu};
}

unsigned write_mask(std::uint32_t token) { return (token >> 16) & 15u; }

bool has_replicate_swizzle(std::uint32_t token) {
    const auto swizzle = (token >> 16) & 0xffu;
    return swizzle == (swizzle & 3u) * 0x55u;
}

std::string reg_name(Register reg) {
    return std::format("d3d_r{}_{}", static_cast<unsigned>(reg.file), reg.index);
}

std::string mask_suffix(unsigned mask) {
    std::string suffix = ".";
    for (unsigned lane = 0; lane < lanes.size(); ++lane) {
        if (mask & (1u << lane)) suffix.push_back(lanes[lane]);
    }
    return suffix;
}

std::string swizzle_suffix(unsigned swizzle) {
    std::string suffix = ".";
    for (unsigned lane = 0; lane < lanes.size(); ++lane) {
        suffix.push_back(lanes[(swizzle >> (2u * lane)) & 3u]);
    }
    return suffix;
}

class Translator {
public:
    explicit Translator(std::span<const std::uint32_t> words, bool extended = false)
        : words_(words), extended_(extended) {}
    ShaderSource run();
    D3dProgramParts run_parts();

private:
    [[noreturn]] void fail(std::string_view detail) const {
        throw std::invalid_argument(std::format("D3D9 DWORD {}: {}", offset_, detail));
    }

    [[nodiscard]] bool vertex() const { return stage_ == Stage::vertex; }
    [[nodiscard]] bool legacy_pixel() const { return !vertex() && model_ == 1; }
    [[nodiscard]] unsigned constant_limit() const { return vertex() ? 256u : model_ == 1 ? 8u : model_ == 2 ? 32u : 224u; }
    [[nodiscard]] unsigned temporary_limit() const {
        return model_ != 1 ? 32u : vertex() ? 12u : minor_ == 4 ? 6u : 2u;
    }
    [[nodiscard]] bool phased_pixel() const { return legacy_pixel() && minor_ == 4; }

    void check_parameter(std::uint32_t token, bool relative = false) const;
    unsigned varying_location(unsigned usage, unsigned index) const;
    void add_attribute(std::vector<Attribute>& attributes, Attribute attribute);
    void declare(Operands operands);
    void define(Operands operands);
    std::size_t arity(Opcode opcode) const;
    void legacy_texture(Opcode opcode, Operands operands);
    void texture_kill(std::uint32_t token);
    void select_output(Register reg, unsigned mask);
    std::string source(Operand operand);
    std::string relative_index(Operand operand);
    std::string boolean(Operand operand);
    std::string comparison(unsigned control, std::string_view left, std::string_view right, bool scalar) const;
    void phased_texture(Opcode opcode, Operands operands);
    bool flow_control(Opcode opcode, unsigned control, Operands operands);
    void open_block(Opcode opcode, std::string_view text);
    void close_block(std::initializer_list<Opcode> openers, std::string_view text);
    void assign(Register reg, unsigned mask, const std::string& value);
    void parse_header();
    void parse_instructions();
    std::string helpers() const;
    std::string texture(Opcode opcode, TextureControl control, Operands operands);
    std::string expression(Opcode opcode, Operands args);
    void instruction(Opcode opcode, TextureControl control, Operands operands);
    std::string glsl() const;

    std::span<const std::uint32_t> words_;
    std::size_t offset_{};
    Stage stage_ = Stage::vertex;
    unsigned model_{};
    unsigned minor_{};
    unsigned runtime_constants_{};
    unsigned pixel_position_mask_{};
    bool executable_ = false;
    bool uses_nrm_ = false;
    bool uses_log_ = false;
    bool uses_legacy_expp_ = false;
    bool uses_legacy_logp_ = false;
    bool uses_lit_ = false;
    bool uses_sincos_ = false;
    bool uses_sincos_sm2_ = false;
    unsigned position_written_{};
    bool depth_written_ = false;
    bool legacy_color_written_ = false;
    std::map<unsigned, std::array<std::uint32_t, 4>> constants_;
    std::set<Register> locals_;
    std::array<unsigned, 32> temporary_writes_{};
    std::set<unsigned> samplers_;
    std::set<unsigned> used_samplers_;
    std::set<unsigned> legacy_coordinates_;
    std::set<unsigned> legacy_texture_writes_;
    struct LegacyMatrix {
        Opcode pad;
        unsigned first_row;
        Register source;
        bool second_row{};
    };
    std::optional<LegacyMatrix> legacy_matrix_;
    std::vector<Attribute> inputs_;
    std::vector<Attribute> outputs_;
    std::string body_;

    // Extended translation only.
    bool extended_ = false;
    bool coissue_ = false;
    bool uses_relative_ = false;
    bool uses_address_ = false;
    bool uses_loop_register_ = false;
    bool uses_predicate_ = false;
    bool phase_seen_ = false;
    bool bool_constants_ = false;
    bool legacy_depth_ = false;
    unsigned int_constants_{};
    unsigned blocks_{}; // For unique names.
    std::uint32_t bump_stages_{};
    std::optional<Operand> predicate_;
    std::vector<Operand> operands_;
    std::map<unsigned, std::array<std::uint32_t, 4>> int_definitions_;
    std::map<unsigned, bool> bool_definitions_;
    std::array<SamplerShape, 16> shapes_{};
    std::vector<Opcode> open_blocks_;
    std::vector<unsigned> loop_ids_;
    bool uses_reflect_ = false;
    bool uses_reciprocal_ = false;
    std::set<unsigned> labels_;
    std::set<unsigned> called_labels_;
    struct Assignment {
        std::size_t offset;
        std::string target;
        std::string suffix;
        std::string value;
    };
    std::optional<Assignment> previous_;
};

void Translator::check_parameter(std::uint32_t token, bool relative) const {
    if ((token & 0x80000000u) == 0 || (token & (relative ? 0x0000c000u : 0x0000e000u)) != 0) {
        fail("invalid register token or unsupported relative addressing");
    }
}

unsigned Translator::varying_location(unsigned usage, unsigned index) const {
    // Match the fixed-function translator's COLOR and TEXCOORD locations.
    if (usage == 10 && index < 2) return index;
    if (extended_) {
        // Sixteen locations are all that Vulkan guarantees.
        if (usage == 5 && index < 8) return 2 + index;
        if (usage == 11 && index == 0) return fog_varying;
        if (usage == 5 && index == 8) return 11;
        if (usage == 3 && index == 0) return 12;
        if (usage == 6 && index == 0) return 13;
        if (usage == 7 && index == 0) return 14;
        if (usage == 10 && index == 2) return 15;
        fail(std::format("unsupported varying semantic (usage {}, index {})", usage, index));
    }
    if (usage == 5 && index < 16) return 2 + index;
    if (usage == 11 && index == 0) return 18;
    fail("unsupported varying semantic (expected COLOR, TEXCOORD, or FOG)");
}

void Translator::add_attribute(std::vector<Attribute>& attributes, Attribute attribute) {
    const auto existing = std::ranges::find_if(attributes, [&](const auto& entry) {
        return entry.position == attribute.position && (entry.position || entry.location == attribute.location);
    });
    if (existing != attributes.end()) {
        fail("duplicate shader interface location or built-in");
    }
    if (std::ranges::any_of(attributes, [&](const auto& entry) {
        return entry.reg == attribute.reg && (entry.components & attribute.components) != 0;
    })) {
        fail("overlapping register components in shader declarations");
    }
    attributes.push_back(attribute);
    locals_.insert(attribute.reg);
}

void Translator::declare(Operands operands) {
    const std::uint32_t info = operands[0];
    const std::uint32_t token = operands[1];
    check_parameter(token);
    const auto reg = reg_of(token);
    const auto mask = write_mask(token);
    const auto modifier = (token >> 20) & 15u;
    if ((info & 0x80000000u) == 0 || mask == 0 || (token & 0x0f000000u) != 0 ||
        (modifier & ~6u) != 0) {
        fail("malformed declaration token");
    }
    if (reg.file == File::sampler && extended_) {
        const auto type = (info >> 27) & 15u;
        if ((info & 0x87ffffffu) != 0x80000000u || type < 2 || type > 4 || mask != 15 || modifier != 0 ||
            reg.index >= 16 || vertex()) {
            fail("unsupported sampler declaration");
        }
        if (!samplers_.insert(reg.index).second) fail("duplicate sampler declaration");
        shapes_[reg.index] = type == 3 ? SamplerShape::cube : type == 4 ? SamplerShape::volume : SamplerShape::flat;
        return;
    }
    if (reg.file == File::sampler) {
        if (info != 0x90000000u || mask != 15 || modifier != 0 ||
            reg.index >= (vertex() ? 4u : 16u) || (vertex() && model_ != 3)) {
            fail("unsupported sampler declaration (expected a 2D sampler)");
        }
        if (!samplers_.insert(reg.index).second) fail("duplicate sampler declaration");
        return;
    }

    if (reg == pixel_position) {
        if (vertex() || model_ != 3 || info != 0x80000000u || modifier != 0 || (mask & ~3u) != 0) {
            fail("invalid PS3 VPOS declaration");
        }
        if (pixel_position_mask_) fail("duplicate PS3 VPOS declaration");
        pixel_position_mask_ = mask;
        locals_.insert(reg);
        return;
    }

    if (extended_ && reg == pixel_face && !vertex() && model_ == 3) {
        locals_.insert(reg);
        return;
    }
    if ((info & ~0x800f000fu) != 0) fail("invalid semantic declaration bits");
    const auto usage = info & 15u;
    const auto semantic_index = (info >> 16) & 15u;
    if (vertex() && reg.file == File::input && reg.index < 16 && modifier == 0) {
        // The caller binds the D3D vertex declaration's v# to Vulkan input location #.
        add_attribute(inputs_, {reg, extended_ ? usage * 16 + semantic_index : reg.index, mask, false, false,
                                usage, semantic_index});
    } else if (vertex() && model_ == 3 && reg.file == File::output && reg.index < 12 && modifier == 0) {
        const bool position = usage == 0 && semantic_index == 0;
        if (position && mask != 15) fail("POSITION0 output requires all four components");
        const bool point_size = extended_ && usage == 4 && semantic_index == 0;
        const auto location = position ? 0u : point_size ? point_size_location
                                                         : varying_location(usage, semantic_index);
        add_attribute(outputs_, {reg, location, mask, false, position});
    } else if (!vertex() && model_ == 2 && reg.file == File::input && reg.index < 2) {
        add_attribute(inputs_, {reg, reg.index, mask, (modifier & 4u) != 0});
    } else if (!vertex() && model_ == 2 && reg.file == File::texture && reg.index < 8) {
        add_attribute(inputs_, {reg, 2 + reg.index, mask, (modifier & 4u) != 0});
    } else if (!vertex() && model_ == 3 && reg.file == File::input && reg.index < 10) {
        add_attribute(inputs_, {reg, varying_location(usage, semantic_index), mask, (modifier & 4u) != 0});
    } else {
        fail("unsupported declaration register or modifier");
    }
}

void Translator::define(Operands operands) {
    const auto token = operands[0];
    check_parameter(token);
    const auto reg = reg_of(token);
    if (reg.file != File::constant || reg.index >= constant_limit() || (token & 0x0fff0000u) != 0x000f0000u) {
        fail("DEF requires an unmodified constant register");
    }
    if (!constants_.try_emplace(reg.index, std::array{
            operands[1].token, operands[2].token, operands[3].token, operands[4].token}).second) {
        fail("duplicate constant definition");
    }
}

void Translator::select_output(Register reg, unsigned mask) {
    if (reg.file == File::temporary && reg.index < temporary_limit()) {
        locals_.insert(reg);
        temporary_writes_[reg.index] |= mask;
        if (legacy_pixel() && reg.index == 0) legacy_color_written_ = true;
        return;
    }
    if (vertex() && model_ == 3 && reg.file == File::output) {
        unsigned declared = 0;
        for (const auto& output : outputs_) {
            if (output.reg == reg) {
                declared |= output.components;
                if (output.position) position_written_ |= mask;
            }
        }
        if ((mask & ~declared) != 0) fail("write to undeclared vertex output components");
        return;
    }
    if (const auto output = std::ranges::find(outputs_, reg, &Attribute::reg); output != outputs_.end()) {
        if (vertex() && output->position) position_written_ |= mask;
        return;
    }
    if (extended_ && legacy_pixel() && reg.file == File::texture && reg.index < 4) {
        locals_.insert(reg); // ps_1_1 to ps_1_3 arithmetic may reuse a texture register.
        return;
    }
    if (extended_ && vertex() && model_ < 3 && reg.file == File::raster && (reg.index == 1 || reg.index == 2)) {
        add_attribute(outputs_, {reg, reg.index == 1 ? fog_varying : point_size_location, 15});
        return;
    }
    if (vertex() && model_ < 3 && reg == Register{File::raster, 0}) {
        add_attribute(outputs_, {reg, 0, 15, false, true});
        position_written_ = mask;
    } else if (vertex() && model_ < 3 && reg.file == File::color && reg.index < 2) {
        add_attribute(outputs_, {reg, reg.index, 15});
    } else if (vertex() && model_ < 3 && reg.file == File::output && reg.index < 8) {
        add_attribute(outputs_, {reg, 2 + reg.index, 15});
    } else if (!vertex() && model_ > 1 && reg.file == File::target && reg.index < 4) {
        add_attribute(outputs_, {reg, reg.index, 15});
    } else if (!vertex() && model_ > 1 && reg == Register{File::depth, 0}) {
        add_attribute(outputs_, {reg, 0, 15, false, true});
    } else {
        fail("unsupported writable register");
    }
}

std::string Translator::relative_index(Operand operand) {
    std::string address = "d3d_a0.x";
    uses_address_ = true;
    if (model_ > 1) {
        const auto reg = reg_of(operand.relative);
        if (reg == Register{File::loop, 0}) {
            uses_loop_register_ = true;
            address = "d3d_aL";
        } else if (reg == Register{File::texture, 0} && vertex()) {
            address = std::format("d3d_a0.{}", lanes[(operand.relative >> 16) & 3u]);
        } else {
            fail("unsupported address register");
        }
    }
    return std::format("{} + {}", address, operand.token & 0x7ffu);
}

std::string Translator::source(Operand operand) {
    const auto token = operand.token;
    const bool relative = extended_ && (token & 0x2000u) != 0;
    check_parameter(token, relative);
    const auto reg = reg_of(token);
    std::string value = reg_name(reg);
    const auto swizzle = (token >> 16) & 0xffu;
    if (reg == pixel_position) {
        unsigned accessed = 0;
        for (unsigned lane = 0; lane < lanes.size(); ++lane) {
            accessed |= 1u << ((swizzle >> (2u * lane)) & 3u);
        }
        if ((accessed & ~pixel_position_mask_) != 0) fail("read from an undeclared PS3 VPOS component");
    } else if (relative) {
        if (reg.file != File::constant || !vertex()) fail("relative addressing requires a vertex constant register");
        uses_relative_ = true;
        runtime_constants_ = constant_limit();
        value = "d3d_constant(" + relative_index(operand) + ')';
    } else if (extended_ && reg == pixel_face) {
        if (!locals_.contains(reg)) fail("read from an undeclared vFace register");
    } else if (reg.file == File::constant && reg.index < constant_limit()) {
        const auto entry = constants_.find(reg.index);
        if (entry == constants_.end()) {
            runtime_constants_ = std::max(runtime_constants_, reg.index + 1);
            value = !extended_ ? std::format("d3d_constants.values[{}]", reg.index)
                : legacy_pixel() ? std::format("clamp(d3d_c[{}], -1.0, 1.0)", reg.index)
                                 : std::format("d3d_c[{}]", reg.index);
        } else {
            const auto& bits = entry->second;
            value = std::format("uintBitsToFloat(uvec4(0x{:08x}u, 0x{:08x}u, 0x{:08x}u, 0x{:08x}u))",
                                bits[0], bits[1], bits[2], bits[3]);
        }
    } else if (reg.file == File::temporary && reg.index < temporary_limit()) {
        locals_.insert(reg);
    } else if (phased_pixel() && reg.file == File::texture && reg.index < 6) {
        legacy_coordinates_.insert(reg.index);
        value = std::format("d3d_input{}", 2 + reg.index);
    } else if (legacy_pixel() && reg.file == File::texture && locals_.contains(reg)) {
        // A SM1 texture instruction has already populated this register. Matrix padding is internal.
    } else if (!std::ranges::any_of(inputs_, [&](const auto& input) { return input.reg == reg; })) {
        if (model_ == 1 && reg.file == File::input && reg.index < (vertex() ? 16u : 2u) &&
            !(extended_ && vertex())) {
            // VS1.1 input registers may be supplied by the separate vertex declaration.
            add_attribute(inputs_, {reg, reg.index, 15});
        } else {
            fail("read from an unsupported or undeclared register");
        }
    }
    value += swizzle_suffix(swizzle);
    switch ((token >> 24) & 15u) {
    case 0: return value;
    case 1: return "(-" + value + ')';
    case 11: return "abs(" + value + ')';
    case 12: return "(-abs(" + value + "))";
    default: break;
    }
    if (legacy_pixel()) {
        switch ((token >> 24) & 15u) {
        case 2: return '(' + value + " - 0.5)";
        case 3: return "(0.5 - " + value + ')';
        case 4: return '(' + value + " * 2.0 - 1.0)";
        case 5: return "(1.0 - " + value + " * 2.0)";
        case 6: return "(1.0 - " + value + ')';
        }
    }
    if (phased_pixel()) {
        switch ((token >> 24) & 15u) {
        case 7: return '(' + value + " * 2.0)";
        case 8: return "(" + value + " * -2.0)";
        case 9:
        case 10: return "d3d_divide(" + value + ')'; // The swizzle already moved the divisor to z.
        }
    }
    fail("unsupported source modifier");
}

void Translator::legacy_texture(Opcode opcode, Operands operands) {
    const auto token = operands[0];
    check_parameter(token);
    const auto reg = reg_of(token);
    if (!legacy_pixel() || reg.file != File::texture || reg.index >= 4 || (token & 0x0fff0000u) != 0x000f0000u) {
        fail("legacy texture instruction requires an unmodified t0–t3 destination");
    }
    if (!legacy_texture_writes_.insert(reg.index).second) fail("repeated texture instruction for one stage");
    std::string value;
    if (opcode == Opcode::texbem || opcode == Opcode::texbeml) {
        check_parameter(operands[1]);
        const auto bump = reg_of(operands[1]);
        if (bump.file != File::texture || bump.index >= reg.index || !locals_.contains(bump) ||
            ((operands[1] >> 16) & 0xfffu) != identity_swizzle) {
            fail("TEXBEM requires an earlier initialized, unmodified texture register");
        }
        legacy_coordinates_.insert(reg.index);
        bump_stages_ |= 1u << reg.index;
        value = std::format("d3d_lookup{0}(d3d_project{0}(d3d_input{1}) + vec3(d3d_bem{0}({2}.xy), 0.0))",
                            reg.index, 2 + reg.index, reg_name(bump));
        if (opcode == Opcode::texbeml) value += std::format(" * d3d_luminance{}({}.z)", reg.index, reg_name(bump));
    } else if (legacy_dependent_texture(opcode) || extended_texture(opcode)) {
        const bool matrix_end = texture_matrix_end(opcode);
        const bool matrix_depth = opcode == Opcode::texm3x2depth;
        const bool matrix_3x2 = opcode == Opcode::texm3x2pad || opcode == Opcode::texm3x2tex || matrix_depth;
        const bool dot_product = matrix_3x2 || opcode == Opcode::texm3x3pad || matrix_end ||
                                 opcode == Opcode::texdp3 || opcode == Opcode::texdp3tex;
        const auto name = [&] {
            switch (opcode) {
            case Opcode::texdp3: return "TEXDP3";
            case Opcode::texdp3tex: return "TEXDP3TEX";
            case Opcode::texm3x2pad: return "TEXM3X2PAD";
            case Opcode::texm3x2tex: return "TEXM3X2TEX";
            case Opcode::texm3x2depth: return "TEXM3X2DEPTH";
            case Opcode::texm3x3pad: return "TEXM3X3PAD";
            case Opcode::texm3x3: return "TEXM3X3";
            case Opcode::texm3x3tex: return "TEXM3X3TEX";
            case Opcode::texm3x3spec: return "TEXM3X3SPEC";
            case Opcode::texm3x3vspec: return "TEXM3X3VSPEC";
            case Opcode::texreg2rgb: return "TEXREG2RGB";
            case Opcode::texreg2gb: return "TEXREG2GB";
            default: return "TEXREG2AR";
            }
        }();
        if (matrix_depth && minor_ != 3) fail("TEXM3X2DEPTH requires pixel shader model 1.3");
        if (!matrix_3x2 && opcode != Opcode::texm3x3pad && opcode != Opcode::texreg2ar && minor_ < 2 &&
            !(extended_ && (opcode == Opcode::texreg2gb || (matrix_end && opcode != Opcode::texm3x3)))) {
            fail(std::format("{} requires pixel shader model 1.2 or 1.3", name));
        }
        const auto source_token = operands[1];
        check_parameter(source_token);
        const auto source_register = reg_of(source_token);
        const auto source_modifier = (source_token >> 24) & 15u;
        if (source_register.file != File::texture || source_register.index >= reg.index ||
            !locals_.contains(source_register) ||
            ((source_token >> 16) & 0xffu) != identity_swizzle ||
            (source_modifier != 0 && !(dot_product && source_modifier == 4))) {
            fail(std::format("{} requires an earlier initialized, {} texture register", name,
                             dot_product ? "unswizzled, unmodified or _bx2" : "unmodified"));
        }
        if (dot_product) {
            legacy_coordinates_.insert(reg.index);
            const auto dot = std::format("dot(d3d_input{}.xyz, ({}).xyz)", 2 + reg.index, source(source_token));
            switch (opcode) {
            case Opcode::texm3x2pad:
                legacy_matrix_.emplace(opcode, reg.index, source_register);
                body_ += std::format("    float d3d_matrix_u{} = {};\n", reg.index, dot);
                return;
            case Opcode::texm3x3pad:
                if (!legacy_matrix_) {
                    legacy_matrix_.emplace(opcode, reg.index, source_register);
                    body_ += std::format("    float d3d_matrix_u{} = {};\n", reg.index, dot);
                } else {
                    if (legacy_matrix_->first_row + 1 != reg.index || legacy_matrix_->source != source_register) {
                        fail("second TEXM3X3PAD requires an adjacent destination and matching source");
                    }
                    legacy_matrix_->second_row = true;
                    body_ += std::format("    float d3d_matrix_v{} = {};\n", legacy_matrix_->first_row, dot);
                }
                return;
            case Opcode::texm3x3:
            case Opcode::texm3x3tex:
            case Opcode::texm3x3spec:
            case Opcode::texm3x3vspec: {
                if (!legacy_matrix_ || !legacy_matrix_->second_row ||
                    legacy_matrix_->first_row + 2 != reg.index || legacy_matrix_->source != source_register) {
                    fail("TEXM3X3 requires two preceding TEXM3X3PAD instructions with adjacent destinations and matching source");
                }
                const auto first_row = legacy_matrix_->first_row;
                legacy_matrix_.reset();
                if (opcode == Opcode::texm3x3) {
                    value = std::format("vec4(d3d_matrix_u{}, d3d_matrix_v{}, {}, 1.0)", first_row, first_row, dot);
                    break;
                }
                value = std::format("vec3(d3d_matrix_u{0}, d3d_matrix_v{0}, {1})", first_row, dot);
                if (opcode != Opcode::texm3x3tex) {
                    uses_reflect_ = true;
                    const auto eye = opcode == Opcode::texm3x3spec ? '(' + source(operands[2]) + ").xyz"
                        : std::format("vec3(d3d_input{}.w, d3d_input{}.w, d3d_input{}.w)",
                                      2 + first_row, 3 + first_row, 4 + first_row);
                    value = "d3d_reflect(" + value + ", " + eye + ')';
                }
                value = std::format("d3d_lookup{}({})", reg.index, value);
                break;
            }
            case Opcode::texm3x2tex:
            case Opcode::texm3x2depth: {
                if (!legacy_matrix_ || legacy_matrix_->first_row + 1 != reg.index ||
                    legacy_matrix_->source != source_register) {
                    fail(std::format("{} requires a preceding TEXM3X2PAD with adjacent destination and matching source",
                                     name));
                }
                const auto first_row = legacy_matrix_->first_row;
                legacy_matrix_.reset();
                if (matrix_depth) {
                    body_ += std::format("    float d3d_matrix_w = {};\n"
                                         "    gl_FragDepth = d3d_matrix_w == 0.0 ? 1.0 : "
                                         "clamp(d3d_matrix_u{} / d3d_matrix_w, 0.0, 1.0);\n", dot, first_row);
                    return;
                }
                value = extended_
                    ? std::format("d3d_lookup{}(vec3(d3d_matrix_u{}, {}, 0.0))", reg.index, first_row, dot)
                    : std::format("texture(d3d_s{}, vec2(d3d_matrix_u{}, {}))", reg.index, first_row, dot);
                break;
            }
            case Opcode::texdp3tex:
                value = extended_ ? std::format("d3d_lookup{}(vec3({}, 0.0, 0.0))", reg.index, dot)
                                  : std::format("texture(d3d_s{}, vec2({}, 0.0))", reg.index, dot);
                break;
            default:
                value = "vec4(" + dot + ')';
                break;
            }
        } else if (extended_) {
            value = std::format("d3d_lookup{}({}.{})", reg.index, reg_name(source_register),
                                opcode == Opcode::texreg2rgb ? "xyz" : opcode == Opcode::texreg2gb ? "yzz" : "wxx");
        } else {
            value = std::format("texture(d3d_s{}, {}.{})", reg.index, reg_name(source_register),
                                opcode == Opcode::texreg2gb ? "yz" : "wx");
        }
    } else {
        legacy_coordinates_.insert(reg.index);
        const auto texcoord = 2 + reg.index;
        value = opcode == Opcode::texcoord
            ? std::format("vec4(clamp(d3d_input{}.xyz, 0.0, 1.0), 1.0)", texcoord)
            : extended_ ? std::format("d3d_lookup{0}(d3d_project{0}(d3d_input{1}))", reg.index, texcoord)
                        : std::format("texture(d3d_s{}, d3d_input{}.xy)", reg.index, texcoord);
    }
    if (opcode != Opcode::texcoord && opcode != Opcode::texdp3 && opcode != Opcode::texm3x3) {
        used_samplers_.insert(reg.index);
    }
    locals_.insert(reg);
    body_ += std::format("    {} = {};\n", reg_name(reg), value);
}

void Translator::texture_kill(std::uint32_t token) {
    if (vertex()) fail("TEXKILL requires a pixel shader");
    check_parameter(token);
    auto mask = write_mask(token);
    if (mask == 0 || (token & 0x0ff00000u) != 0) fail("TEXKILL requires a nonzero mask and no modifiers");
    if (model_ < 3 && mask != 15) fail("TEXKILL requires a full write mask before shader model 3");

    const auto reg = reg_of(token);
    std::string value;
    if (phased_pixel()) {
        value = reg_name(reg);
        if (reg.file == File::texture && reg.index < 6) {
            legacy_coordinates_.insert(reg.index);
            value = std::format("d3d_input{}", 2 + reg.index);
        } else if (reg.file != File::temporary || reg.index >= temporary_limit()) {
            fail("TEXKILL requires a temporary or texture register");
        }
        mask = 7;
    } else if (legacy_pixel()) {
        if (reg.file != File::texture || reg.index >= 4) fail("Legacy TEXKILL requires a texture coordinate register");
        if (!legacy_texture_writes_.insert(reg.index).second) fail("repeated texture instruction for one stage");
        legacy_coordinates_.insert(reg.index);
        value = std::format("d3d_input{}", 2 + reg.index);
        mask = 7; // PS 1.1–1.3 checks interpolated XYZ even when the texture register has been written.
    } else if (reg.file == File::temporary && reg.index < temporary_limit()) {
        if (!extended_ && (temporary_writes_[reg.index] & mask) != mask)
            fail("TEXKILL reads an uninitialized temporary component");
        value = reg_name(reg);
    } else {
        if (reg.file != (model_ == 2 ? File::texture : File::input)) fail("TEXKILL requires a temporary or input register");
        unsigned declared{};
        for (const auto& input : inputs_) {
            if (input.reg == reg) declared |= input.components;
        }
        if ((declared & mask) != mask) fail("TEXKILL reads an undeclared input component");
        value = reg_name(reg);
    }
    value += mask_suffix(mask);
    const auto count = std::popcount(mask);
    const auto condition = count == 1 ? value + " < 0.0" : std::format("any(lessThan({}, vec{}(0.0)))", value, count);
    body_ += "    if (" + condition + ") discard;\n";
}

void Translator::phased_texture(Opcode opcode, Operands operands) {
    const auto token = operands[0];
    check_parameter(token);
    const auto reg = reg_of(token);
    if (reg.file != File::temporary || reg.index >= temporary_limit() || write_mask(token) == 0) {
        fail("PS 1.4 texture instructions require a temporary destination");
    }
    if (opcode == Opcode::texdepth) {
        legacy_depth_ = true;
        body_ +=
            std::format("    gl_FragDepth = {0}.y == 0.0 ? 1.0 : clamp({0}.x / {0}.y, 0.0, 1.0);\n", reg_name(reg));
        return;
    }
    std::string value;
    if (opcode == Opcode::bem) {
        bump_stages_ |= 1u << reg.index;
        value = std::format("vec4(({}).xy + d3d_bem{}(({}).xy), 0.0, 0.0)", source(operands[1]), reg.index,
                            source(operands[2]));
    } else if (opcode == Opcode::texcoord) {
        value = source(operands[1]);
    } else {
        used_samplers_.insert(reg.index);
        value = std::format("d3d_lookup{}(({}).xyz)", reg.index, source(operands[1]));
    }
    select_output(reg, write_mask(token));
    assign(reg, write_mask(token), value);
}

// Writes the masked value, honouring the predicate and a preceding coissued instruction.
void Translator::assign(Register reg, unsigned mask, const std::string& value) {
    const auto suffix = mask_suffix(mask);
    const auto target = reg_name(reg);
    if (coissue_) {
        // Both halves of a pair read the registers as they were before it.
        auto first = std::move(*previous_);
        previous_.reset();
        body_.resize(first.offset);
        const auto pair = std::format("d3d_pair{}", blocks_++);
        body_ += std::format("    vec4 {} = {};\n", pair, first.value);
        body_ += std::format("    {}{} = ({}){};\n", target, suffix, value, suffix);
        body_ += std::format("    {}{} = {}{};\n", first.target, first.suffix, pair, first.suffix);
        return;
    }
    if (predicate_) {
        const auto token = predicate_->token;
        const bool inverted = ((token >> 24) & 15u) == 13;
        const auto condition = "d3d_p0" + swizzle_suffix((token >> 16) & 0xffu) + suffix;
        const auto current = target + suffix;
        const auto replacement = '(' + value + ')' + suffix;
        body_ += std::format("    {} = mix({}, {}, {});\n", current, inverted ? replacement : current,
                             inverted ? current : replacement, condition);
        return;
    }
    if (extended_ && legacy_pixel()) previous_ = Assignment{body_.size(), target, suffix, value};
    body_ += std::format("    {}{} = ({}){};\n", target, suffix, value, suffix);
}

std::string Translator::boolean(Operand operand) {
    const auto token = operand.token;
    check_parameter(token);
    const auto reg = reg_of(token);
    const auto modifier = (token >> 24) & 15u;
    if (modifier != 0 && modifier != 13) fail("unsupported boolean source modifier");
    std::string value;
    if (reg == Register{File::predicate, 0}) {
        uses_predicate_ = true;
        value = std::format("d3d_p0.{}", lanes[(token >> 16) & 3u]);
    } else if (reg.file == File::boolean && reg.index < 16) {
        if (const auto entry = bool_definitions_.find(reg.index); entry != bool_definitions_.end()) {
            value = entry->second ? "true" : "false";
        } else {
            bool_constants_ = true;
            value = std::format("((d3d_b.x & {}u) != 0u)", 1u << reg.index);
        }
    } else {
        fail("expected a boolean constant or predicate register");
    }
    return modifier ? "!" + value : value;
}

std::string Translator::comparison(unsigned control, std::string_view left, std::string_view right, bool scalar) const {
    constexpr std::array<std::array<std::string_view, 2>, 7> operators{{
        {}, {">", "greaterThan"}, {"==", "equal"}, {">=", "greaterThanEqual"},
        {"<", "lessThan"}, {"!=", "notEqual"}, {"<=", "lessThanEqual"},
    }};
    if (control == 0 || control >= operators.size()) fail("invalid comparison");
    return scalar ? std::format("({}).x {} ({}).x", left, operators[control][0], right)
                  : std::format("{}({}, {})", operators[control][1], left, right);
}

void Translator::open_block(Opcode opcode, std::string_view text) {
    open_blocks_.push_back(opcode);
    body_ += text;
}

void Translator::close_block(std::initializer_list<Opcode> openers, std::string_view text) {
    if (open_blocks_.empty() || std::ranges::find(openers, open_blocks_.back()) == openers.end()) {
        fail("unbalanced flow control");
    }
    open_blocks_.pop_back();
    body_ += text;
}

bool Translator::flow_control(Opcode opcode, unsigned control, Operands operands) {
    const auto integer = [&](Operand operand) {
        check_parameter(operand.token);
        const auto reg = reg_of(operand.token);
        if (reg.file != File::integer || reg.index >= 16) fail("expected an integer constant register");
        if (const auto entry = int_definitions_.find(reg.index); entry != int_definitions_.end()) {
            const auto& value = entry->second;
            return std::format("ivec4({}, {}, {}, {})", std::bit_cast<std::int32_t>(value[0]),
                               std::bit_cast<std::int32_t>(value[1]), std::bit_cast<std::int32_t>(value[2]),
                               std::bit_cast<std::int32_t>(value[3]));
        }
        int_constants_ = std::max(int_constants_, reg.index + 1);
        return std::format("d3d_i[{}]", reg.index);
    };
    const auto label = [&](Operand operand) {
        check_parameter(operand.token);
        const auto reg = reg_of(operand.token);
        if (reg.file != File::label || reg.index >= 2048) fail("expected a label");
        return reg.index;
    };
    const auto in_loop = [&] {
        return std::ranges::any_of(open_blocks_,
                                   [](Opcode block) { return block == Opcode::rep || block == Opcode::loop; });
    };
    switch (opcode) {
    case Opcode::if_: open_block(opcode, "    if (" + boolean(operands[0]) + ") {\n"); return true;
    case Opcode::ifc: {
        const auto left = source(operands[0]);
        open_block(opcode, "    if (" + comparison(control, left, source(operands[1]), true) + ") {\n");
        return true;
    }
    case Opcode::else_:
        close_block({Opcode::if_, Opcode::ifc}, "    } else {\n");
        open_blocks_.push_back(opcode);
        return true;
    case Opcode::endif: close_block({Opcode::if_, Opcode::ifc, Opcode::else_}, "    }\n"); return true;
    case Opcode::rep: {
        const auto counter = std::format("d3d_n{}", blocks_++);
        open_block(opcode, std::format("    for (int {0} = 0; {0} < min(({1}).x, 255); ++{0}) {{\n", counter,
                                       integer(operands[0])));
        return true;
    }
    case Opcode::endrep: close_block({Opcode::rep}, "    }\n"); return true;
    case Opcode::loop: {
        check_parameter(operands[0].token);
        if (reg_of(operands[0].token) != Register{File::loop, 0}) fail("LOOP requires aL");
        uses_loop_register_ = true;
        const auto id = blocks_++;
        open_block(opcode, std::format("    {{\n    ivec4 d3d_range{0} = {1};\n    int d3d_saved{0} = d3d_aL;\n"
                                       "    d3d_aL = d3d_range{0}.y;\n"
                                       "    for (int d3d_n{0} = 0; d3d_n{0} < min(d3d_range{0}.x, 255); "
                                       "++d3d_n{0}, d3d_aL += d3d_range{0}.z) {{\n", id, integer(operands[1])));
        loop_ids_.push_back(id);
        return true;
    }
    case Opcode::endloop:
        if (loop_ids_.empty()) fail("unbalanced flow control");
        close_block({Opcode::loop}, std::format("    }}\n    d3d_aL = d3d_saved{};\n    }}\n", loop_ids_.back()));
        loop_ids_.pop_back();
        return true;
    case Opcode::break_:
    case Opcode::breakc:
    case Opcode::breakp: {
        if (!in_loop()) fail("break outside a loop");
        std::string condition;
        if (opcode == Opcode::breakp) condition = boolean(operands[0]);
        if (opcode == Opcode::breakc) {
            const auto left = source(operands[0]);
            condition = comparison(control, left, source(operands[1]), true);
        }
        body_ += condition.empty() ? "    break;\n" : "    if (" + condition + ") break;\n";
        return true;
    }
    case Opcode::call:
    case Opcode::callnz: {
        const auto target = label(operands[0]);
        called_labels_.insert(target);
        const auto call = std::format("d3d_label{}();\n", target);
        body_ += opcode == Opcode::call ? "    " + call : "    if (" + boolean(operands[1]) + ") " + call;
        return true;
    }
    case Opcode::ret: body_ += "    return;\n"; return true;
    case Opcode::label: {
        const auto target = label(operands[0]);
        if (!open_blocks_.empty() || !labels_.insert(target).second) fail("misplaced or duplicate label");
        body_ += std::format("}}\nvoid d3d_label{}() {{\n", target);
        return true;
    }
    case Opcode::setp: {
        const auto token = operands[0].token;
        check_parameter(token);
        if (reg_of(token) != Register{File::predicate, 0} || write_mask(token) == 0) fail("SETP requires p0");
        uses_predicate_ = true;
        const auto left = source(operands[1]);
        const auto suffix = mask_suffix(write_mask(token));
        body_ += std::format("    d3d_p0{} = {}{};\n", suffix,
                             comparison(control, left, source(operands[2]), false), suffix);
        return true;
    }
    default: return false;
    }
}

std::string Translator::texture(Opcode opcode, TextureControl control, Operands operands) {
    const bool explicit_lod = opcode == Opcode::texldl;
    if (opcode == Opcode::texldd && (vertex() || (model_ != 3 && !(extended_ && minor_ == 1)))) {
        fail("TEXLDD requires pixel shader model 3");
    }
    if ((vertex() && !explicit_lod) || (explicit_lod && model_ != 3)) {
        fail("texture opcode is unavailable for this shader stage or model");
    }
    if (vertex() && extended_) fail("vertex texture sampling is unsupported");
    const auto [destination, coordinate_token, sampler_token] = std::array{operands[0], operands[1], operands[2]};
    if (model_ == 2 && control != TextureControl::none) {
        if (reg_of(destination).file != File::temporary || write_mask(destination) != 15) {
            fail("PS 2 projected or biased sampling requires a full temporary destination");
        }
        const auto coordinate_file = reg_of(coordinate_token).file;
        if ((coordinate_file != File::texture && coordinate_file != File::temporary) ||
            ((coordinate_token >> 16) & 0xfffu) != identity_swizzle) {
            fail("PS 2 projected or biased sampling requires unmodified t# or r# coordinates");
        }
    }
    const auto sampler = reg_of(sampler_token);
    check_parameter(sampler_token);
    const auto sampler_swizzle = (sampler_token >> 16) & 0xffu;
    if (sampler.file != File::sampler || !samplers_.contains(sampler.index) ||
        ((sampler_token >> 24) & 15u) != 0 || (model_ == 2 && sampler_swizzle != identity_swizzle)) {
        fail("TEXLD requires a declared 2D sampler with supported modifiers");
    }
    used_samplers_.insert(sampler.index);
    const auto coordinates = source(coordinate_token);
    std::string result;
    const auto shape = shapes_[sampler.index];
    if (shape != SamplerShape::flat) {
        const auto name = std::format("texture{}(d3d_s{}, ",
                                      explicit_lod               ? "Lod"
                                      : opcode == Opcode::texldd ? "Grad"
                                                                 : "",
                                      sampler.index);
        result = name + '(' + coordinates + ").xyz";
        if (opcode == Opcode::texldd) {
            result += std::format(", ({}).xyz, ({}).xyz", source(operands[3]), source(operands[4]));
        } else if (explicit_lod || control == TextureControl::bias) {
            result += ", (" + coordinates + ").w";
        } else if (control == TextureControl::project && shape == SamplerShape::volume) {
            result += " / (" + coordinates + ").w";
        }
        result += ')';
    } else if (explicit_lod) {
        result = std::format("textureLod(d3d_s{}, ({}).xy, ({}).w)", sampler.index, coordinates, coordinates);
    } else if (opcode == Opcode::texldd) {
        const auto gradient_x = source(operands[3]);
        const auto gradient_y = source(operands[4]);
        result = std::format("textureGrad(d3d_s{}, ({}).xy, ({}).xy, ({}).xy)",
                             sampler.index, coordinates, gradient_x, gradient_y);
    } else if (control == TextureControl::project) {
        result = std::format("textureProj(d3d_s{}, ({}).xyw)", sampler.index, coordinates);
    } else if (control == TextureControl::bias) {
        result = std::format("texture(d3d_s{}, ({}).xy, ({}).w)", sampler.index, coordinates, coordinates);
    } else {
        result = std::format("texture(d3d_s{}, ({}).xy)", sampler.index, coordinates);
    }
    return result + swizzle_suffix(sampler_swizzle);
}

std::string Translator::expression(Opcode opcode, Operands args) {
    const auto a = source(args[0]);
    if (opcode == Opcode::sgn) {
        // The two scratch operands have undefined contents after SGN.
        return "sign(" + a + ')';
    }
    if (opcode >= Opcode::m4x4 && opcode <= Opcode::m3x2) {
        const auto first = reg_of(args[1]);
        if (!vertex() || first.file != File::constant || ((args[1] >> 16) & 0xfffu) != identity_swizzle) {
            fail("matrix instructions require an unmodified vertex constant register");
        }
        const bool four = opcode == Opcode::m4x4 || opcode == Opcode::m4x3;
        const auto rows = opcode == Opcode::m4x4 || opcode == Opcode::m3x4 ? 4u : opcode == Opcode::m3x2 ? 2u : 3u;
        const auto selection = four ? "" : ".xyz";
        std::string value = "vec4(";
        for (unsigned i = 0; i < 4; ++i) {
            if (i) value += ", ";
            value += i < rows ? std::format("dot(({}){}, ({}){})", a, selection, source(args[1].offset(i)), selection)
                              : "0.0";
        }
        return value + ')';
    }
    if (args.size() == 1) {
        if (extended_ && (opcode == Opcode::rcp || opcode == Opcode::rsq)) {
            uses_reciprocal_ = true;
            return std::format("vec4(d3d_{}(({}).x))", opcode == Opcode::rcp ? "rcp" : "rsq", a);
        }
        switch (opcode) {
        case Opcode::mov: return a;
        case Opcode::abs: return "abs(" + a + ')';
        case Opcode::frc: return "fract(" + a + ')';
        case Opcode::rcp: return "vec4(1.0 / (" + a + ").x)";
        case Opcode::rsq: return "vec4(inversesqrt(abs((" + a + ").x)))";
        case Opcode::expp:
            if (model_ == 1) {
                uses_legacy_expp_ = true;
                return "d3d_expp_legacy((" + a + ").x)";
            }
            [[fallthrough]];
        case Opcode::exp: return "vec4(exp2((" + a + ").x))";
        case Opcode::dsx: return "dFdx(" + a + ')';
        case Opcode::dsy: return "dFdy(" + a + ')';
        case Opcode::logp:
            if (model_ == 1) {
                uses_log_ = uses_legacy_logp_ = true;
                return "d3d_logp_legacy((" + a + ").x)";
            }
            [[fallthrough]];
        case Opcode::log:
            uses_log_ = true;
            return "vec4(d3d_log2((" + a + ").x))";
        case Opcode::lit:
            uses_lit_ = true;
            return "d3d_light(" + a + ')';
        case Opcode::nrm:
            uses_nrm_ = true;
            return "d3d_normalize(" + a + ')';
        case Opcode::sincos:
            uses_sincos_ = true;
            return "d3d_sincos((" + a + ").x)";
        default: fail("unsupported unary arithmetic opcode");
        }
    }
    const auto b = source(args[1]);
    if (args.size() == 3) {
        const auto c = source(args[2]);
        switch (opcode) {
        case Opcode::mad: return std::format("{} * {} + {}", a, b, c);
        case Opcode::lrp: return std::format("mix({}, {}, {})", c, b, a);
        case Opcode::cnd:
            if (phased_pixel()) return std::format("mix({}, {}, greaterThan({}, vec4(0.5)))", c, b, a);
            return std::format("({}).a > 0.5 ? {} : {}", a, b, c);
        case Opcode::cmp: return std::format("mix({}, {}, greaterThanEqual({}, vec4(0.0)))", c, b, a);
        case Opcode::sincos:
            uses_sincos_sm2_ = true;
            return std::format("d3d_sincos_sm2(({}).x, {}, {})", a, b, c);
        case Opcode::dp2add: {
            if (vertex() || model_ < 2) fail("DP2ADD requires pixel shader model 2 or 3");
            if (!has_replicate_swizzle(args[2])) fail("DP2ADD requires a third-source replicate swizzle");
            return std::format("vec4(dot(({}).xy, ({}).xy) + ({}).x)", a, b, c);
        }
        default: fail("unsupported ternary arithmetic opcode");
        }
    }
    switch (opcode) {
    case Opcode::add: return std::format("{} + {}", a, b);
    case Opcode::sub: return std::format("{} - {}", a, b);
    case Opcode::mul: return std::format("{} * {}", a, b);
    case Opcode::dp3: return std::format("vec4(dot(({}).xyz, ({}).xyz))", a, b);
    case Opcode::dp4: return std::format("vec4(dot({}, {}))", a, b);
    case Opcode::crs: return std::format("vec4(cross(({}).xyz, ({}).xyz), 0.0)", a, b);
    case Opcode::pow:
        if (extended_) {
            uses_log_ = true;
            return std::format("vec4(exp2(({}).x * d3d_log2(({}).x)))", b, a);
        }
        return std::format("vec4(pow(abs(({}).x), ({}).x))", a, b);
    case Opcode::dst: return std::format("vec4(1.0, ({}).y * ({}).y, ({}).z, ({}).w)", a, b, a, b);
    case Opcode::min: return std::format("min({}, {})", a, b);
    case Opcode::max: return std::format("max({}, {})", a, b);
    case Opcode::slt: return std::format("mix(vec4(0.0), vec4(1.0), lessThan({}, {}))", a, b);
    case Opcode::sge: return std::format("mix(vec4(0.0), vec4(1.0), greaterThanEqual({}, {}))", a, b);
    default: fail("unsupported binary arithmetic opcode");
    }
}

std::size_t Translator::arity(Opcode opcode) const {
    if (extended_) {
        switch (opcode) {
        case Opcode::ret: case Opcode::else_: case Opcode::endif: case Opcode::endrep: case Opcode::endloop:
        case Opcode::break_: case Opcode::phase:
            return 0;
        case Opcode::call: case Opcode::label: case Opcode::if_: case Opcode::rep: case Opcode::breakp:
        case Opcode::texdepth:
            return 1;
        case Opcode::callnz: case Opcode::loop: case Opcode::ifc: case Opcode::breakc: case Opcode::mova:
        case Opcode::defb: case Opcode::texbem: case Opcode::texbeml: case Opcode::texm3x3tex:
        case Opcode::texm3x3vspec: case Opcode::texreg2rgb:
            return 2;
        case Opcode::setp: case Opcode::texm3x3spec: case Opcode::bem: return 3;
        case Opcode::defi: return 5;
        case Opcode::texcoord: case Opcode::texld:
            if (phased_pixel()) return 2;
            break;
        default: break;
        }
    }
    switch (opcode) {
    case Opcode::nop: return 0;
    case Opcode::sincos: return model_ == 2 ? 4 : 2;
    case Opcode::texcoord: return 1;
    case Opcode::texkill: return 1;
    case Opcode::texld: return legacy_pixel() ? 1 : 3;
    case Opcode::mov: case Opcode::rcp: case Opcode::rsq: case Opcode::abs: case Opcode::frc: case Opcode::dcl:
    case Opcode::nrm: case Opcode::exp: case Opcode::log: case Opcode::expp: case Opcode::logp:
    case Opcode::lit: case Opcode::dsx: case Opcode::dsy: case Opcode::texreg2ar: case Opcode::texreg2gb:
    case Opcode::texdp3: case Opcode::texdp3tex: case Opcode::texm3x2pad: case Opcode::texm3x2tex:
    case Opcode::texm3x2depth: case Opcode::texm3x3pad: case Opcode::texm3x3:
        return 2;
    case Opcode::add: case Opcode::sub: case Opcode::mul: case Opcode::dp3: case Opcode::dp4: case Opcode::min:
    case Opcode::crs: case Opcode::dst: case Opcode::pow:
    case Opcode::max: case Opcode::slt: case Opcode::sge: case Opcode::texldl:
    case Opcode::m4x4: case Opcode::m4x3: case Opcode::m3x4: case Opcode::m3x3: case Opcode::m3x2:
        return 3;
    case Opcode::mad: case Opcode::lrp: case Opcode::cmp: case Opcode::cnd: case Opcode::dp2add: case Opcode::sgn: return 4;
    case Opcode::def: case Opcode::texldd: return 5;
    default: fail(std::format("unsupported opcode {}", static_cast<unsigned>(opcode)));
    }
}

void Translator::instruction(Opcode opcode, TextureControl control, Operands operands) {
    if (opcode == Opcode::nop) return;
    if (opcode == Opcode::dcl || opcode == Opcode::def) {
        if (executable_) fail("declaration or DEF follows executable instructions");
        if (legacy_pixel() && opcode == Opcode::dcl) fail("DCL is unavailable in pixel shader model 1");
        if (opcode == Opcode::dcl) declare(operands);
        else define(operands);
        return;
    }
    if (opcode == Opcode::defb || opcode == Opcode::defi) {
        if (executable_) fail("declaration or DEF follows executable instructions");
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
        if (predicate_) fail("unsupported predicated instruction");
        return;
    }
    const auto token = operands[0];
    if (predicate_ && opcode == Opcode::texkill) fail("unsupported predicated instruction");
    if (opcode == Opcode::texkill) {
        texture_kill(token);
        return;
    }
    if (phased_pixel() && (opcode == Opcode::texcoord || opcode == Opcode::texld || opcode == Opcode::texdepth ||
                           opcode == Opcode::bem)) {
        phased_texture(opcode, operands);
        return;
    }
    if (extended_texture(opcode) && !legacy_pixel()) fail("texture instruction requires pixel shader model 1");
    if (phased_pixel() && (legacy_dependent_texture(opcode) || extended_texture(opcode))) {
        fail("texture instruction is unavailable in PS 1.4");
    }
    if (opcode == Opcode::texcoord || legacy_dependent_texture(opcode) || extended_texture(opcode) ||
        (opcode == Opcode::texld && legacy_pixel())) {
        legacy_texture(opcode, operands);
        return;
    }
    check_parameter(token);
    const auto mask = write_mask(token);
    const auto modifier = (token >> 20) & 15u;
    const auto shift = (token >> 24) & 15u;
    if (mask == 0 || (modifier & ~3u) != 0 ||
        (shift != 0 && (!legacy_pixel() || (shift != 1 && shift != 2 && shift != 15 &&
                                            !(phased_pixel() && (shift == 3 || shift == 13 || shift == 14)))))) {
        fail("invalid destination write mask or unsupported modifier");
    }
    const auto destination = reg_of(token);
    if (extended_ && vertex() && destination == Register{File::texture, 0}) {
        if ((opcode != Opcode::mova || model_ < 2) && (opcode != Opcode::mov || model_ > 1)) {
            fail("invalid write to the address register");
        }
        if (predicate_ || modifier != 0) fail("unsupported address register modifier");
        uses_address_ = true;
        const auto suffix = mask_suffix(mask);
        // vs_1_1 rounds down. MOVA rounds to nearest.
        body_ += std::format("    d3d_a0{} = ivec4({}({})){};\n", suffix, opcode == Opcode::mov ? "floor" : "roundEven",
                             source(operands[1]), suffix);
        return;
    }
    if (opcode == Opcode::mova || opcode == Opcode::texdepth || opcode == Opcode::bem) fail("misplaced instruction");
    if (opcode == Opcode::cnd && !phased_pixel() && (!legacy_pixel() || operands[1] != 0x80ff0000u)) {
        fail("CND requires r0.a in pixel shader model 1.1–1.3");
    }
    if (opcode == Opcode::sgn) {
        if (!vertex() || model_ < 2) fail("SGN requires vertex shader model 2 or 3");
        const auto first = operands[2];
        const auto second = operands[3];
        const auto scratch = [this](std::uint32_t parameter) {
            check_parameter(parameter);
            const auto reg = reg_of(parameter);
            return reg.file == File::temporary && reg.index < temporary_limit() &&
                   ((parameter >> 16) & 0xfffu) == identity_swizzle;
        };
        if (!scratch(first) || !scratch(second) || reg_of(first) == reg_of(second)) {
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
    if ((opcode == Opcode::dst || opcode == Opcode::lit) && !vertex()) {
        fail("DST and LIT require a vertex shader");
    }
    if ((opcode == Opcode::dsx || opcode == Opcode::dsy) &&
        (vertex() || (model_ != 3 && !(extended_ && model_ == 2 && minor_ == 1)))) {
        fail("DSX and DSY require pixel shader model 3");
    }
    if (opcode >= Opcode::m4x4 && opcode <= Opcode::m3x2) {
        const auto maximum_mask = opcode == Opcode::m4x4 || opcode == Opcode::m3x4 ? 15u : opcode == Opcode::m3x2 ? 3u : 7u;
        if ((mask & ~maximum_mask) != 0) fail("invalid matrix destination mask");
    }
    const auto reg = reg_of(token);
    if (!vertex() && model_ >= 2 && reg == Register{File::depth, 0}) {
        if (mask != 15 || !has_replicate_swizzle(operands[1])) {
            fail("oDepth requires a default write mask and a source replicate swizzle");
        }
        if (model_ == 2 && (opcode != Opcode::mov || modifier != 0 ||
                            ((operands[1] >> 24) & 15u) != 0 || depth_written_)) {
            fail("PS2 oDepth requires a single unmodified MOV");
        }
        depth_written_ = true;
    }
    if (opcode == Opcode::pow) {
        if (model_ < 2) fail("POW requires shader model 2 or 3");
        if (!has_replicate_swizzle(operands[1]) || !has_replicate_swizzle(operands[2])) {
            fail("POW requires two source replicate swizzles");
        }
        if (reg.file != File::temporary || reg == reg_of(operands[2])) {
            fail("POW requires a temporary destination distinct from the exponent");
        }
    }
    if (opcode == Opcode::sincos) {
        if (model_ < 2) fail("SINCOS requires shader model 2 or 3");
        if (reg.file != File::temporary || (mask & ~3u) != 0) {
            fail("SINCOS requires a temporary destination with mask .x, .y or .xy");
        }
        if (!has_replicate_swizzle(operands[1])) fail("SINCOS requires an angle replicate swizzle");
        if (model_ == 2) {
            if (reg == reg_of(operands[1])) fail("SM2 SINCOS requires a destination distinct from the angle");
            const auto first = reg_of(operands[2]);
            const auto second = reg_of(operands[3]);
            if (first.file != File::constant || second.file != File::constant || first == second ||
                ((operands[2] >> 16) & 0xfffu) != identity_swizzle ||
                ((operands[3] >> 16) & 0xfffu) != identity_swizzle) {
                fail("SM2 SINCOS requires two different unmodified constant registers");
            }
        }
    }
    if (opcode == Opcode::crs || opcode == Opcode::nrm) {
        if (model_ < 2) fail("CRS and NRM require shader model 2 or 3");
        if (reg.file != File::temporary || reg == reg_of(operands[1]) ||
            (opcode == Opcode::crs && reg == reg_of(operands[2]))) {
            fail("CRS and NRM require a temporary destination distinct from its sources");
        }
    }
    if (opcode == Opcode::crs && ((mask & 8u) || ((operands[1] >> 16) & 0xffu) != identity_swizzle ||
        ((operands[2] >> 16) & 0xffu) != identity_swizzle)) {
        fail("CRS requires an XYZ write mask and identity source swizzles");
    }
    select_output(reg, mask);
    auto value = opcode == Opcode::texld || opcode == Opcode::texldd || opcode == Opcode::texldl
        ? texture(opcode, control, operands) : expression(opcode, operands.subspan(1));
    if (shift) value = std::format("({}) * {}", value, 
                                   shift == 1 ? "2.0" : shift == 2 ? "4.0" : shift == 3 ? "8.0"
                                   : shift == 13 ? "0.125" : shift == 14 ? "0.25" : "0.5");
    if (modifier & 1u) value = "clamp(" + value + ", 0.0, 1.0)";
    assign(reg, mask, value);
}

std::string Translator::helpers() const {
    std::string code;
    if (uses_nrm_) {
        code += "vec4 d3d_normalize(vec4 value) {\n"
                "    float squared_length = dot(value.xyz, value.xyz);\n"
                "    float scale = squared_length == 0.0 ? uintBitsToFloat(0x7f7fffffu) : inversesqrt(squared_length);\n"
                "    return value * scale;\n"
                "}\n";
    }
    if (uses_log_) {
        code += "float d3d_log2(float value) {\n"
                "    float magnitude = abs(value);\n"
                "    return magnitude == 0.0 ? uintBitsToFloat(0xff7fffffu) : log2(magnitude);\n"
                "}\n";
    }
    if (uses_legacy_expp_) {
        code += "vec4 d3d_expp_legacy(float value) {\n"
                "    return vec4(exp2(floor(value)), fract(value), exp2(value), 1.0);\n"
                "}\n";
    }
    if (uses_legacy_logp_) {
        // Match the finite zero sentinel from D3D9 software vertex processing.
        code += "vec4 d3d_logp_legacy(float value) {\n"
                "    uint magnitude = floatBitsToUint(value) & 0x7fffffffu;\n"
                "    float logarithm = d3d_log2(value);\n"
                "    float exponent = magnitude == 0u ? logarithm : float(int(magnitude >> 23u) - 127);\n"
                "    float significand = uintBitsToFloat((magnitude & 0x007fffffu) | 0x3f800000u);\n"
                "    return vec4(exponent, significand, logarithm, 1.0);\n"
                "}\n";
    }
    if (uses_lit_) {
        code += "vec4 d3d_light(vec4 value) {\n"
                "    bool illuminated = value.x > 0.0;\n"
                "    float exponent = clamp(value.w, -127.99609375, 127.99609375);\n"
                "    float specular = illuminated && value.y > 0.0 ? pow(value.y, exponent) : 0.0;\n"
                "    return vec4(1.0, illuminated ? value.x : 0.0, specular, 1.0);\n"
                "}\n";
    }
    if (uses_sincos_) {
        code += "vec4 d3d_sincos(float angle) {\n"
                "    return vec4(cos(angle), sin(angle), 0.0, 0.0);\n"
                "}\n";
    }
    if (uses_sincos_sm2_) {
        code += "vec4 d3d_sincos_sm2(float angle, vec4 first, vec4 second) {\n"
                "    vec2 squared = vec2(angle * angle);\n"
                "    vec2 half_angle = fma(squared, first.xy, first.wz);\n"
                "    half_angle = fma(half_angle, squared, second.xy);\n"
                "    half_angle = fma(half_angle, squared, second.wz);\n"
                "    half_angle.x *= angle;\n"
                "    vec2 doubled = 2.0 * half_angle * half_angle.x;\n"
                "    return vec4(second.z - doubled.x, doubled.y, 0.0, 0.0);\n"
                "}\n";
    }
    if (uses_reciprocal_) {
        // A finite result keeps later products with zero at zero.
        code += "float d3d_rcp(float value) {\n"
                "    return value == 0.0 ? uintBitsToFloat(0x7f7fffffu) : 1.0 / value;\n"
                "}\n"
                "float d3d_rsq(float value) {\n"
                "    return value == 0.0 ? uintBitsToFloat(0x7f7fffffu) : inversesqrt(abs(value));\n"
                "}\n";
    }
    if (uses_reflect_) {
        code += "vec3 d3d_reflect(vec3 normal, vec3 eye) {\n"
                "    float squared_length = dot(normal, normal);\n"
                "    return squared_length == 0.0 ? -eye : 2.0 * dot(normal, eye) / squared_length * normal - eye;\n"
                "}\n";
    }
    if (phased_pixel()) {
        code += "vec4 d3d_divide(vec4 value) {\n"
                "    return value.z == 0.0 ? vec4(1.0) : vec4(value.xy / value.z, value.z, value.w);\n"
                "}\n";
    }
    return code;
}

std::string Translator::glsl() const {
    std::string code = "#version 450\n";
    if (runtime_constants_) {
        code += std::format("layout(std140, set = 1, binding = {}) uniform D3DConstants {{ vec4 values[{}]; }} d3d_constants;\n",
                            vertex() ? 0 : 1, runtime_constants_);
    }
    for (const auto sampler : used_samplers_) {
        code += std::format("layout(set = 0, binding = {}) uniform sampler2D d3d_s{};\n",
                            (vertex() ? 16u : 0u) + sampler, sampler);
    }
    for (const auto& input : inputs_) {
        code += std::format("layout(location = {}) {}in vec4 d3d_input{};\n", input.location,
                            input.centroid ? "centroid " : "", input.location);
    }
    for (const auto stage : legacy_coordinates_) {
        code += std::format("layout(location = {}) in vec4 d3d_input{};\n", 2 + stage, 2 + stage);
    }
    for (const auto& output : outputs_) {
        if (!output.position) {
            code += std::format("layout(location = {}) out vec4 d3d_output{};\n", output.location, output.location);
        }
    }
    code += helpers();
    code += "void main() {\n";
    for (const auto reg : locals_) code += std::format("    vec4 {} = vec4(0.0);\n", reg_name(reg));
    for (const auto& input : inputs_) {
        const auto suffix = mask_suffix(input.components);
        const auto load = std::format("d3d_input{}{}", input.location, suffix);
        code += std::format("    {}{} = {};\n", reg_name(input.reg), suffix,
                            !vertex() && model_ < 3 && input.reg.file == File::input
                            ? "clamp(" + load + ", 0.0, 1.0)" : load);
    }
    if (pixel_position_mask_) {
        // D3D9 VPOS names pixel centers at integer framebuffer coordinates.
        const auto suffix = mask_suffix(pixel_position_mask_);
        code += std::format("    {}{} = (gl_FragCoord - vec4(0.5)){};\n",
                            reg_name(pixel_position), suffix, suffix);
    }
    code += body_;
    for (const auto& output : outputs_) {
        if (output.position) {
            code += vertex() ? std::format("    gl_Position = {};\n", reg_name(output.reg))
                             : std::format("    gl_FragDepth = {}.x;\n", reg_name(output.reg));
        } else {
            const auto suffix = mask_suffix(output.components);
            if (output.components != 15) {
                code += std::format("    d3d_output{} = vec4(0.0);\n", output.location);
            }
            code += std::format("    d3d_output{}{} = {}{};\n", output.location, suffix, reg_name(output.reg), suffix);
        }
    }
    code += "}\n";
    return code;
}

void Translator::parse_header() {
    if (words_.empty() || words_.size() > max_shader_words) fail("invalid shader token count");
    const auto version = words_.front();
    const auto kind = version >> 16;
    model_ = (version >> 8) & 0xffu;
    stage_ = kind == 0xfffe ? Stage::vertex : Stage::fragment;
    minor_ = version & 0xffu;
    const bool modern = ((model_ == 2 || model_ == 3) && minor_ == 0) || (extended_ && model_ == 2 && minor_ == 1);
    const bool legacy = model_ == 1 && minor_ >= 1 && minor_ <= (vertex() ? 1u : extended_ ? 4u : 3u);
    if ((kind != 0xfffe && kind != 0xffff) || (!modern && !legacy)) {
        fail("expected VS 1.1, PS 1.1–1.3, or D3D9 vertex/pixel shader model 2.0 or 3.0");
    }
}

void Translator::parse_instructions() {
    for (std::size_t cursor = 1; cursor < words_.size();) {
        offset_ = cursor;
        const auto token = words_[cursor++];
        const auto opcode = static_cast<Opcode>(token & 0xffffu);
        if (opcode == Opcode::end) {
            if (legacy_matrix_) {
                fail(legacy_matrix_->pad == Opcode::texm3x2pad ? "incomplete TEXM3X2PAD sequence"
                                                             : "incomplete TEXM3X3PAD sequence");
            }
            if (token != 0xffffu || cursor != words_.size()) fail("malformed END or trailing tokens");
            if (legacy_pixel() && legacy_color_written_) {
                add_attribute(outputs_, {Register{File::temporary, 0}, 0, 15});
            }
            if ((vertex() && (extended_ ? position_written_ == 0 : position_written_ != 15)) ||
                (!vertex() && outputs_.empty() && !legacy_depth_)) {
                fail("missing or incompletely written shader output");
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
            if (legacy_matrix_->pad == Opcode::texm3x2pad) {
                if (opcode != Opcode::texm3x2tex && opcode != Opcode::texm3x2depth) {
                    fail("TEXM3X2PAD must be followed by TEXM3X2TEX or TEXM3X2DEPTH");
                }
            } else if (legacy_matrix_->second_row ? !(opcode == Opcode::texm3x3 ||
                                                      (extended_ && texture_matrix_end(opcode)))
                                                  : opcode != Opcode::texm3x3pad) {
                fail("TEXM3X3 requires two consecutive TEXM3X3PAD instructions before TEXM3X3");
            }
        }
        const bool predicated = extended_ && model_ > 1 && (token & 0x10000000u) != 0;
        coissue_ = extended_ && legacy_pixel() && (token & 0x40000000u) != 0;
        if ((token & 0xf0000000u & ~(predicated ? 0x10000000u : 0u) & ~(coissue_ ? 0x40000000u : 0u)) != 0) {
            fail("unsupported predication or coissue");
        }
        if (coissue_ && !previous_) fail("coissue without a preceding arithmetic instruction");
        if (!coissue_) previous_.reset();
        const auto control = static_cast<TextureControl>((token >> 16) & 0xffu);
        const bool compares =
            extended_ && (opcode == Opcode::ifc || opcode == Opcode::breakc || opcode == Opcode::setp);
        if (control != TextureControl::none && !compares &&
            (opcode != Opcode::texld || vertex() || legacy_pixel() ||
             (control != TextureControl::project && control != TextureControl::bias))) {
            fail("unsupported opcode control");
        }
        const auto count = arity(opcode);
        const bool literal = opcode == Opcode::def || opcode == Opcode::defi || opcode == Opcode::defb ||
                             opcode == Opcode::dcl;
        const std::size_t length = (token >> 24) & 15u;
        if (!(extended_ && model_ > 1 && !literal) && length != (model_ == 1 ? 0 : count)) {
            fail("incorrect instruction length");
        }
        operands_.clear();
        predicate_.reset();
        const auto first = cursor;
        const auto expected = count + (predicated ? 1u : 0u);
        while (operands_.size() < expected) {
            if (cursor >= words_.size()) fail("truncated instruction");
            Operand operand{words_[cursor++], 0};
            if (extended_ && model_ > 1 && !literal && (operand.token & 0x80002000u) == 0x80002000u) {
                if (cursor >= words_.size()) fail("truncated instruction");
                operand.relative = words_[cursor++];
                check_parameter(operand.relative);
            }
            operands_.push_back(operand);
        }
        if (extended_ && model_ > 1 && cursor - first != length) fail("incorrect instruction length");
        if (predicated) {
            // The predicate follows the destination.
            if (operands_.size() < 2) fail("unsupported predicated instruction");
            predicate_ = operands_[1];
            check_parameter(*predicate_);
            const auto modifier = (predicate_->token >> 24) & 15u;
            if (reg_of(*predicate_) != Register{File::predicate, 0} || (modifier != 0 && modifier != 13)) {
                fail("unsupported predicate register");
            }
            uses_predicate_ = true;
            operands_.erase(operands_.begin() + 1);
        }
        instruction(opcode, control, operands_);
    }
    offset_ = words_.size();
    fail("missing END token");
}

ShaderSource Translator::run() {
    parse_header();
    parse_instructions();
    return {stage_, glsl()};
}

D3dProgramParts Translator::run_parts() {
    using Role = D3dVariable::Role;
    parse_header();
    body_ = "void d3d_main() {\n";
    parse_instructions();
    D3dProgramParts parts{.stage = stage_, .model = model_, .minor = minor_};
    for (const auto& input : inputs_) {
        parts.inputs.push_back({vertex() ? Role::attribute : Role::varying, reg_name(input.reg), input.location,
                                input.usage, input.index, input.components, input.centroid});
    }
    for (const auto& output : outputs_) {
        const auto role = output.position ? (vertex() ? Role::position : Role::depth)
            : !vertex() ? Role::color : output.location == point_size_location ? Role::point_size : Role::varying;
        parts.outputs.push_back({role, reg_name(output.reg), output.location, 0, 0, output.components, false});
    }
    for (const auto reg : locals_) {
        const auto value = reg == pixel_position ? "gl_FragCoord - vec4(0.5)"
            : reg == pixel_face ? "vec4(gl_FrontFacing ? 1.0 : -1.0)"
            : vertex() && (reg.file == File::output || reg.file == File::color) ? "vec4(0.0, 0.0, 0.0, 1.0)"
            : "vec4(0.0)";
        parts.globals += std::format("vec4 {} = {};\n", reg_name(reg), value);
    }
    if (uses_address_) parts.globals += "ivec4 d3d_a0 = ivec4(0);\n";
    if (uses_loop_register_) parts.globals += "int d3d_aL = 0;\n";
    if (uses_predicate_) parts.globals += "bvec4 d3d_p0 = bvec4(false);\n";
    for (const auto label : labels_) parts.globals += std::format("void d3d_label{}();\n", label);
    if (uses_relative_) {
        parts.globals += "vec4 d3d_constant(int index) {\n    switch (index) {\n";
        for (const auto& [index, bits] : constants_) {
            parts.globals += std::format("    case {}: return uintBitsToFloat(uvec4(0x{:08x}u, 0x{:08x}u, 0x{:08x}u, "
                                         "0x{:08x}u));\n", index, bits[0], bits[1], bits[2], bits[3]);
        }
        parts.globals += std::format("    default: return index >= 0 && index < {} ? d3d_c[index] : vec4(0.0);\n"
                                     "    }}\n}}\n", runtime_constants_);
    }
    parts.globals += helpers();
    parts.body = std::move(body_) + "}\n";
    parts.float_constants = runtime_constants_;
    parts.int_constants = int_constants_;
    parts.bool_constants = bool_constants_;
    for (const auto sampler : used_samplers_) parts.samplers |= 1u << sampler;
    parts.shapes = shapes_;
    for (const auto stage : legacy_coordinates_) parts.coordinates |= 1u << stage;
    parts.bump_stages = bump_stages_;
    return parts;
}

} // namespace

ShaderSource translate_d3d(std::span<const std::uint32_t> words) { return Translator(words).run(); }

D3dProgramParts translate_d3d_parts(std::span<const std::uint32_t> words) {
    return Translator(words, true).run_parts();
}

} // namespace pirates::shader
