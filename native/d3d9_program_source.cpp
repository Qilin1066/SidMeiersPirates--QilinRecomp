#include "d3d9_program_source.hpp"

#include "fixed_function_shader.hpp"
#include "legacy_shader.hpp"

#include <bit>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

namespace pirates::d3d9::detail {
namespace {

using Role = shader::D3dVariable::Role;

constexpr std::string_view lanes = "xyzw";

std::string mask_suffix(unsigned mask) {
    std::string result = ".";
    for (unsigned lane = 0; lane < 4; ++lane) {
        if (mask & (1u << lane)) result.push_back(lanes[lane]);
    }
    return result;
}

// Declares uniform members and the matching packing steps together.
class UniformBlock {
public:
    void add(std::string_view declaration, Slot slot, std::uint32_t count, std::uint32_t first = 0) {
        members_ += std::format("    {};\n", declaration);
        segments_.push_back({slot, static_cast<std::uint16_t>(first), static_cast<std::uint16_t>(count), bytes_});
        bytes_ += count * 16;
    }
    [[nodiscard]] std::string declaration(unsigned binding) const {
        return members_.empty() ? std::string{}
            : std::format("layout(std140, set = 0, binding = {}) uniform D3DConstants {{\n{}}};\n", binding, members_);
    }
    [[nodiscard]] std::uint32_t bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::vector<Segment> take_segments() noexcept { return std::move(segments_); }

private:
    std::string members_;
    std::vector<Segment> segments_;
    std::uint32_t bytes_{};
};

void add_shader_constants(UniformBlock& block, const shader::D3dProgramParts& parts) {
    if (parts.bool_constants) block.add("uvec4 d3d_b", Slot::bools, 1);
    if (parts.int_constants) {
        block.add(std::format("ivec4 d3d_i[{}]", parts.int_constants), Slot::ints, parts.int_constants);
    }
    if (parts.float_constants) {
        block.add(std::format("vec4 d3d_c[{}]", parts.float_constants), Slot::floats, parts.float_constants);
    }
}

BuiltProgram finish(ProgramStage stage, UniformBlock& block, const std::string& glsl) {
    BuiltProgram result;
    result.program = std::make_shared<Program>();
    result.program->stage = stage;
    result.program->constant_bytes = block.bytes();
    result.program->spirv = shader::compile_spirv(
        {stage == ProgramStage::vertex ? shader::Stage::vertex : shader::Stage::fragment, glsl});
    result.segments = block.take_segments();
    return result;
}

std::string transform(std::string_view vector, std::string_view matrix, unsigned columns, unsigned first = 0) {
    auto result = std::format("vec{}(", columns);
    for (unsigned column = 0; column < columns; ++column) {
        result += std::format("{}dot({}, {}[{}])", column ? ", " : "", vector, matrix, first + column);
    }
    return result + ')';
}

// ---- Vertex programs

class VertexSource {
public:
    explicit VertexSource(const VertexKey& key) : key_(key) {}

    BuiltProgram bytecode(const shader::D3dProgramParts& parts);
    BuiltProgram fixed_function();

private:
    std::string attribute(unsigned location) {
        attributes_ |= 1u << location;
        return std::format("d3d_attribute{}", location);
    }
    [[nodiscard]] bool needs(unsigned varying) const noexcept { return (key_.varyings & (1u << varying)) != 0; }
    void position();
    void blended_position();
    void clip(std::string_view vector);
    void lighting();
    void fog();
    void texcoord(unsigned stage);
    BuiltProgram assemble(std::string_view globals);

    const VertexKey& key_;
    UniformBlock block_;
    std::string body_;
    std::uint32_t attributes_{};
    bool eye_{};
    bool normal_{};
};

void VertexSource::clip(std::string_view vector) {
    for (unsigned plane = 0; plane < key_.clip_planes; ++plane) {
        body_ += std::format("    gl_ClipDistance[{0}] = dot({1}, d3d_planes[{0}]);\n", plane, vector);
    }
}

BuiltProgram VertexSource::assemble(std::string_view globals) {
    std::string glsl = "#version 450\n" + block_.declaration(0);
    for (unsigned location = 0; location < 16; ++location) {
        if (attributes_ & (1u << location)) {
            glsl += std::format("layout(location = {0}) in vec4 d3d_attribute{0};\n", location);
        }
        if (needs(location)) glsl += std::format("layout(location = {0}) out vec4 d3d_output{0};\n", location);
    }
    // Passes that differ only in state must produce identical depths.
    glsl += "invariant gl_Position;\n";
    if (key_.clip_planes) glsl += std::format("out float gl_ClipDistance[{}];\n", key_.clip_planes);
    glsl += globals;
    glsl += "void main() {\n" + body_ + "}\n";
    auto result = finish(ProgramStage::vertex, block_, glsl);
    result.program->attribute_mask = attributes_;
    result.program->clip_distances = key_.clip_planes;
    return result;
}

constexpr std::string_view store_position =
    "    gl_Position = vec4(position.x + position.w * d3d_viewport.x, position.w * d3d_viewport.y - position.y, "
    "position.z, position.w);\n";

BuiltProgram VertexSource::bytecode(const shader::D3dProgramParts& parts) {
    block_.add("vec4 d3d_viewport", Slot::viewport, 1);
    if (key_.clip_planes) {
        block_.add(std::format("vec4 d3d_planes[{}]", key_.clip_planes), Slot::clip_planes, key_.clip_planes);
    }
    add_shader_constants(block_, parts);
    for (const auto& input : parts.inputs) {
        const auto location = attribute_location(input.usage, input.index);
        if (!location) {
            throw std::runtime_error(std::format("Unsupported vertex shader input: usage {}, index {}", input.usage,
                                                 input.index));
        }
        body_ += std::format("    {} = {};\n", input.name, attribute(*location));
    }
    body_ += "    d3d_main();\n";
    std::uint32_t written = 0;
    std::string stores;
    std::string point_size = "d3d_viewport.z";
    for (const auto& output : parts.outputs) {
        if (output.role == Role::position) {
            body_ += std::format("    vec4 position = {};\n", output.name);
        } else if (output.role == Role::point_size) {
            point_size = output.name + ".x";
        } else if (needs(output.location)) {
            written |= 1u << output.location;
            const auto suffix = mask_suffix(output.mask);
            const bool saturate = parts.model < 3 && (output.location < 2 || output.location == fog_varying);
            if (output.mask != 15) {
                stores += std::format("    d3d_output{} = vec4(0.0, 0.0, 0.0, 1.0);\n", output.location);
            }
            stores += std::format("    d3d_output{}{} = {};\n", output.location, suffix,
                                  saturate ? std::format("clamp({}{}, 0.0, 1.0)", output.name, suffix)
                                           : output.name + suffix);
        }
    }
    body_ += store_position;
    body_ += std::format("    gl_PointSize = {};\n", point_size);
    clip("position");
    body_ += stores;
    for (unsigned location = 0; location < 16; ++location) {
        if (needs(location) && !(written & (1u << location))) {
            body_ += std::format("    d3d_output{} = {};\n", location,
                                 location == 0 || location == fog_varying ? "vec4(1.0)"
                                 : location == 1 ? "vec4(0.0)" : "vec4(0.0, 0.0, 0.0, 1.0)");
        }
    }
    return assemble(parts.globals + parts.body);
}

void VertexSource::blended_position() {
    const unsigned count = key_.matrices;
    const unsigned palette = key_.indexed ? 256u : count;
    block_.add(std::format("vec4 d3d_world[{}]", palette * 3), Slot::world, palette * 3);
    block_.add("vec4 d3d_view[3]", Slot::view, 3);
    block_.add("vec4 d3d_projection[4]", Slot::projection, 4);
    if (count > 1) {
        body_ += std::format("    vec4 weights = {};\n", attribute(1));
        // The last weight completes the sum to one.
        body_ += count == 2 ? "    weights.y = 1.0 - weights.x;\n"
               : count == 3 ? "    weights.z = 1.0 - weights.x - weights.y;\n"
                            : "    weights.w = 1.0 - weights.x - weights.y - weights.z;\n";
    } else {
        body_ += "    vec4 weights = vec4(1.0);\n";
    }
    if (key_.indexed) {
        const auto indices = attribute(2);
        body_ += key_.packed_indices
            ? std::format("    ivec4 indices = ivec4({}.zyxw * 255.0 + 0.5) * 3;\n", indices)
            : std::format("    ivec4 indices = clamp(ivec4({}), 0, 255) * 3;\n", indices);
    } else {
        body_ += "    ivec4 indices = ivec4(0, 3, 6, 9);\n";
    }
    body_ += std::format("    vec4 object = {};\n    vec3 blended = vec3(0.0);\n", attribute(0));
    if (normal_) body_ += std::format("    vec3 source = {}.xyz;\n    vec3 direction = vec3(0.0);\n", attribute(3));
    body_ += std::format(
        "    for (int i = 0; i < {}; ++i) {{\n"
        "        int m = indices[i];\n"
        "        blended += weights[i] * vec3(dot(object, d3d_world[m]), dot(object, d3d_world[m + 1]), "
        "dot(object, d3d_world[m + 2]));\n{}    }}\n", count, normal_ ?
        "        direction += weights[i] * vec3(dot(source, d3d_world[m].xyz), dot(source, d3d_world[m + 1].xyz), "
        "dot(source, d3d_world[m + 2].xyz));\n" : "");
    body_ += std::format("    vec3 eye = {};\n", transform("vec4(blended, 1.0)", "d3d_view", 3));
    body_ += std::format("    vec4 position = {};\n", transform("vec4(eye, 1.0)", "d3d_projection", 4));
    if (normal_) {
        body_ += "    vec3 normal = vec3(dot(direction, d3d_view[0].xyz), dot(direction, d3d_view[1].xyz), "
                 "dot(direction, d3d_view[2].xyz));\n";
    }
}

void VertexSource::position() {
    if (key_.pretransformed) {
        block_.add("vec4 d3d_target[2]", Slot::pretransform, 2);
        body_ += std::format(
            "    vec4 screen = {};\n"
            "    float depth = screen.w == 0.0 ? 1.0 : 1.0 / screen.w;\n"
            "    gl_Position = vec4((screen.xyz * d3d_target[0].xyz + d3d_target[1].xyz) * depth, depth);\n"
            "    gl_PointSize = d3d_target[1].w;\n", attribute(0));
        return;
    }
    block_.add("vec4 d3d_viewport", Slot::viewport, 1);
    if (key_.matrices) {
        blended_position();
    } else {
        block_.add("vec4 d3d_transform[4]", Slot::world_view_projection, 4);
        const auto object = attribute(0);
        body_ += std::format("    vec4 position = {};\n", transform(object, "d3d_transform", 4));
        if (eye_) {
            block_.add("vec4 d3d_world_view[3]", Slot::world_view, 3);
            body_ += std::format("    vec3 eye = {};\n", transform(object, "d3d_world_view", 3));
        }
        if (normal_) {
            block_.add("vec4 d3d_normal[3]", Slot::normal, 3);
            const auto source = attribute(3) + ".xyz";
            body_ += std::format("    vec3 normal = vec3(dot({0}, d3d_normal[0].xyz), dot({0}, d3d_normal[1].xyz), "
                                 "dot({0}, d3d_normal[2].xyz));\n", source);
        }
    }
    if (normal_ && key_.normalize) {
        body_ += "    normal *= inversesqrt(max(dot(normal, normal), 1e-30));\n";
    }
    body_ += store_position;
    if (key_.point_scale) {
        block_.add("vec4 d3d_point[2]", Slot::point_scale, 2);
        body_ += "    float distance = length(eye);\n"
                 "    float divisor = dot(d3d_point[0].xyz, vec3(1.0, distance, distance * distance));\n"
                 "    gl_PointSize = clamp(d3d_point[0].w * inversesqrt(max(divisor, 1e-30)), d3d_point[1].x, "
                 "d3d_point[1].y);\n";
    } else {
        body_ += "    gl_PointSize = d3d_viewport.z;\n";
    }
    if (key_.clip_planes) {
        block_.add(std::format("vec4 d3d_planes[{}]", key_.clip_planes), Slot::eye_planes, key_.clip_planes);
        clip("vec4(eye, 1.0)");
    }
}

void VertexSource::lighting() {
    block_.add("vec4 d3d_global_ambient;\n    vec4 d3d_material[4];\n    vec4 d3d_power;\n"
               "    vec4 d3d_lights[48]", Slot::lighting, lighting_registers);
    constexpr std::array names{"diffuse", "ambient", "specular", "emissive"};
    for (unsigned index = 0; index < names.size(); ++index) {
        const auto source = key_.sources[index];
        body_ += std::format("    vec4 material_{} = {};\n", names[index],
                             source ? attribute(4u + source) : std::format("d3d_material[{}]", index));
    }
    if (!key_.normal) body_ += "    const vec3 normal = vec3(0.0);\n";
    body_ +=
        "    vec3 ambient = d3d_global_ambient.rgb;\n"
        "    vec3 diffuse = vec3(0.0);\n"
        "    vec3 specular = vec3(0.0);\n"
        "    for (int i = 0; i < int(d3d_global_ambient.w); ++i) {\n"
        "        int base = i * 6;\n"
        "        vec4 light_diffuse = d3d_lights[base];\n"
        "        vec4 light_specular = d3d_lights[base + 1];\n"
        "        vec4 light_ambient = d3d_lights[base + 2];\n"
        "        vec4 light_position = d3d_lights[base + 3];\n"
        "        vec4 light_direction = d3d_lights[base + 4];\n"
        "        vec4 light_cone = d3d_lights[base + 5];\n"
        "        vec3 to_light = -light_direction.xyz;\n"
        "        float strength = 1.0;\n"
        "        if (light_diffuse.w != 3.0) {\n"
        "            vec3 offset = light_position.xyz - eye;\n"
        "            float range = length(offset);\n"
        "            if (range > light_specular.w) continue;\n"
        "            to_light = range > 0.0 ? offset / range : vec3(0.0);\n"
        "            strength = 1.0 / max(light_position.w + range * (light_direction.w + range * light_cone.x), "
        "1e-30);\n"
        "            if (light_diffuse.w == 2.0) {\n"
        "                float rho = dot(-to_light, light_direction.xyz);\n"
        "                if (rho <= light_cone.z) {\n"
        "                    strength = 0.0;\n"
        "                } else if (rho < light_cone.y) {\n"
        "                    strength *= pow((rho - light_cone.z) / (light_cone.y - light_cone.z), light_ambient.w);\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        ambient += strength * light_ambient.rgb;\n"
        "        float facing = dot(normal, to_light);\n"
        "        if (facing > 0.0) {\n"
        "            diffuse += strength * facing * light_diffuse.rgb;\n";
    if (key_.specular) {
        body_ += key_.local_viewer
            ? "            vec3 halfway = to_light - eye * inversesqrt(max(dot(eye, eye), 1e-30));\n"
            : "            vec3 halfway = to_light - vec3(0.0, 0.0, 1.0);\n";
        body_ +=
            "            float shine = dot(normal, halfway) * inversesqrt(max(dot(halfway, halfway), 1e-30));\n"
            "            if (shine > 0.0) {\n"
            "                specular += strength * (d3d_power.x == 0.0 ? 1.0 : pow(shine, d3d_power.x)) * "
            "light_specular.rgb;\n"
            "            }\n";
    }
    body_ += "        }\n    }\n";
    if (needs(0)) {
        body_ += "    d3d_output0 = clamp(vec4(material_ambient.rgb * ambient + material_diffuse.rgb * diffuse + "
                 "material_emissive.rgb, material_diffuse.a), 0.0, 1.0);\n";
    }
    if (needs(1)) {
        body_ += key_.specular
            ? "    d3d_output1 = clamp(vec4(material_specular.rgb * specular, material_specular.a), 0.0, 1.0);\n"
            : "    d3d_output1 = vec4(0.0);\n";
    }
}

void VertexSource::fog() {
    std::string factor = "1.0";
    if (key_.fog == FogMode::vertex) {
        factor = attribute(6) + ".a";
    } else if (key_.fog != FogMode::none) {
        block_.add("vec4 d3d_fog", Slot::fog, 1);
        body_ += key_.range_fog ? "    float fog_distance = length(eye);\n" : "    float fog_distance = abs(eye.z);\n";
        factor = key_.fog == FogMode::linear ? "(d3d_fog.x - fog_distance) * d3d_fog.y"
               : key_.fog == FogMode::exp ? "exp(-fog_distance * d3d_fog.z)"
                                          : "exp(-pow(fog_distance * d3d_fog.z, 2.0))";
    }
    body_ += std::format("    d3d_output{} = vec4(clamp({}, 0.0, 1.0));\n", fog_varying, factor);
}

void VertexSource::texcoord(unsigned stage) {
    const auto& key = key_.texcoords[stage];
    std::string value;
    std::string extension; // The implied 1 and zeros that take part in a transform.
    switch (key.generation) {
    case 0:
        if (key.size == 0) {
            value = "vec4(0.0, 0.0, 0.0, 1.0)";
        } else {
            value = attribute(7u + key.source);
            if (key.count) {
                constexpr std::array shapes{"vec4({}.x, 1.0, 0.0, 0.0)", "vec4({}.xy, 1.0, 0.0)", "vec4({}.xyz, 1.0)",
                                            "{}"};
                value = std::vformat(shapes[key.size - 1u], std::make_format_args(value));
            }
        }
        break;
    case 1: value = "vec4(normal, 1.0)"; break;
    case 2: value = "vec4(eye, 1.0)"; break;
    case 3: value = "vec4(reflect(normalize(eye), normalize(normal)), 1.0)"; break;
    case 4:
        body_ += std::format("    vec3 sphere{0} = reflect(normalize(eye), normalize(normal));\n"
                             "    sphere{0}.xy /= 2.0 * max(length(sphere{0} - vec3(0.0, 0.0, 1.0)), 1e-15);\n", stage);
        value = std::format("vec4(sphere{}.xy + 0.5, 0.0, 1.0)", stage);
        break;
    default: throw std::runtime_error("Unsupported D3DTSS_TEXCOORDINDEX generation mode");
    }
    body_ += std::format("    vec4 texcoord{} = {};\n", stage, value);
    if (key.count) {
        const auto matrix = std::format("d3d_texture{}", stage);
        block_.add(std::format("vec4 {}[4]", matrix), Slot::texture_matrix, 4, stage);
        constexpr std::array fills{"", ", 0.0, 0.0, 1.0", ", 0.0, 1.0", ", 1.0", ""};
        const auto name = std::format("texcoord{}", stage);
        body_ += std::format("    {} = vec4({}{});\n", name,
                             key.count == 1 ? std::format("dot({}, {}[0])", name, matrix)
                                            : transform(name, matrix, key.count), fills[key.count]);
    }
    if (key.divisor && key.divisor != 4) {
        body_ += std::format("    texcoord{0}.w = texcoord{0}.{1};\n", stage, lanes[key.divisor - 1u]);
    }
    body_ += std::format("    d3d_output{} = texcoord{};\n", texcoord_varying + stage, stage);
}

BuiltProgram VertexSource::fixed_function() {
    const bool distance_fog = needs(fog_varying) && key_.fog != FogMode::none && key_.fog != FogMode::vertex;
    eye_ = key_.lighting || distance_fog || key_.clip_planes || key_.point_scale;
    bool texture_normal = false;
    for (unsigned stage = 0; stage < texture_stages; ++stage) {
        if (needs(texcoord_varying + stage)) {
            const auto generation = key_.texcoords[stage].generation;
            eye_ = eye_ || generation >= 2;
            texture_normal = texture_normal || generation == 1 || generation >= 3;
        }
    }
    normal_ = key_.normal && (key_.lighting || texture_normal);
    position();
    if (texture_normal && !key_.normal && !key_.lighting) body_ += "    const vec3 normal = vec3(0.0, 0.0, -1.0);\n";
    if (key_.lighting) {
        lighting();
    } else {
        if (needs(0)) body_ += std::format("    d3d_output0 = {};\n", key_.color0 ? attribute(5) : "vec4(1.0)");
        if (needs(1)) body_ += std::format("    d3d_output1 = {};\n", key_.color1 ? attribute(6) : "vec4(0.0)");
    }
    for (unsigned stage = 0; stage < texture_stages; ++stage) {
        if (needs(texcoord_varying + stage)) texcoord(stage);
    }
    if (needs(fog_varying)) fog();
    for (unsigned location = fog_varying + 1; location < 16; ++location) {
        if (needs(location)) body_ += std::format("    d3d_output{} = vec4(0.0, 0.0, 0.0, 1.0);\n", location);
    }
    return assemble({});
}

// ---- Pixel programs

class PixelSource {
public:
    explicit PixelSource(const PixelKey& key) : key_(key) {}

    BuiltProgram bytecode(const shader::D3dProgramParts& parts);
    BuiltProgram fixed_function();

private:
    void varying(unsigned location) { varyings_ |= 1u << location; }
    void sampler(unsigned index, unsigned shape) {
        samplers_ |= 1u << index;
        shapes_[index] = static_cast<ImageKind>(shape - 1);
    }
    void bump_constants(unsigned stage) {
        if (bump_stages_ & (1u << stage)) return;
        bump_stages_ |= 1u << stage;
        block_.add(std::format("vec4 d3d_bump{}[2]", stage), Slot::bump, 2, stage);
    }
    void finish_color();
    BuiltProgram assemble(std::string_view globals);

    const PixelKey& key_;
    UniformBlock block_;
    std::string body_;
    std::uint32_t varyings_{};
    std::uint32_t centroid_{};
    std::uint32_t samplers_{};
    std::uint32_t bump_stages_{};
    std::uint32_t outputs_{1};
    std::array<ImageKind, pixel_samplers> shapes_{};
};

BuiltProgram PixelSource::assemble(std::string_view globals) {
    std::string glsl = "#version 450\n" + block_.declaration(1);
    for (unsigned index = 0; index < pixel_samplers; ++index) {
        if (samplers_ & (1u << index)) {
            constexpr std::array types{"sampler2D", "samplerCube", "sampler3D"};
            glsl += std::format("layout(set = 0, binding = {}) uniform {} d3d_s{};\n", 2 + index,
                                types[static_cast<std::size_t>(shapes_[index])], index);
        }
    }
    for (unsigned location = 0; location < 16; ++location) {
        const auto bit = 1u << location;
        if (!(varyings_ & bit)) continue;
        if (key_.sprite && location >= texcoord_varying && location < texcoord_varying + texture_stages) {
            glsl += std::format("vec4 d3d_input{} = vec4(gl_PointCoord, 0.0, 1.0);\n", location);
            varyings_ &= ~bit;
        } else {
            glsl += std::format("layout(location = {0}) {1}in vec4 d3d_input{0};\n", location,
                                key_.flat && location < 2 ? "flat " : centroid_ & bit ? "centroid " : "");
        }
    }
    for (unsigned location = 0; location < render_targets; ++location) {
        if (outputs_ & (1u << location)) {
            glsl += std::format("layout(location = {0}) out vec4 d3d_output{0};\n", location);
        }
    }
    glsl += globals;
    glsl += "void main() {\n" + body_ + "}\n";
    auto result = finish(ProgramStage::pixel, block_, glsl);
    result.program->sampler_mask = samplers_;
    result.program->sampler_kinds = shapes_;
    result.varyings = varyings_;
    return result;
}

// Alpha test, fog and gamma, in D3D9 order, on the variable `color`.
void PixelSource::finish_color() {
    if (key_.fog != FogMode::none || key_.alpha_function) block_.add("vec4 d3d_final", Slot::output, 1);
    if (key_.alpha_function == 1) {
        body_ += "    discard;\n";
    } else if (key_.alpha_function) {
        constexpr std::array<std::string_view, 8> operators{"", "", "<", "==", "<=", ">", "!=", ">="};
        // Compared as eight-bit values, so that equality is exact.
        body_ += std::format("    if (!(floor(clamp(color.a, 0.0, 1.0) * 255.0 + 0.5) {} d3d_final.a)) discard;\n",
                             operators[key_.alpha_function]);
    }
    if (key_.fog != FogMode::none) {
        std::string factor;
        if (key_.fog == FogMode::vertex) {
            varying(fog_varying);
            factor = std::format("d3d_input{}.x", fog_varying);
        } else {
            block_.add("vec4 d3d_fog", Slot::fog, 1);
            body_ +=
                std::format("    float fog_distance = {};\n", key_.fog_w ? "1.0 / gl_FragCoord.w" : "gl_FragCoord.z");
            factor = key_.fog == FogMode::linear ? "(d3d_fog.x - fog_distance) * d3d_fog.y"
                   : key_.fog == FogMode::exp ? "exp(-fog_distance * d3d_fog.z)"
                                              : "exp(-pow(abs(fog_distance * d3d_fog.z), 2.0))";
        }
        body_ += std::format("    color.rgb = mix(d3d_final.rgb, color.rgb, clamp({}, 0.0, 1.0));\n", factor);
    }
    if (key_.srgb) {
        body_ += "    vec3 linear = clamp(color.rgb, 0.0, 1.0);\n"
                 "    color.rgb = mix(1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055, linear * 12.92, "
                 "lessThanEqual(linear, vec3(0.0031308)));\n";
    }
    body_ += "    d3d_output0 = color;\n";
}

BuiltProgram PixelSource::bytecode(const shader::D3dProgramParts& parts) {
    add_shader_constants(block_, parts);
    std::string globals;
    for (unsigned index = 0; index < pixel_samplers; ++index) {
        if (!(parts.samplers & (1u << index))) continue;
        if (parts.model > 1) {
            sampler(index, 1u + static_cast<unsigned>(parts.shapes[index]));
            continue;
        }
        const auto& stage = key_.stages[index];
        sampler(index, stage.shape);
        globals += std::format("vec4 d3d_lookup{0}(vec3 value) {{ return texture(d3d_s{0}, value{1}); }}\n", index,
                               stage.shape == 1 ? ".xy" : "");
        globals += std::format("vec3 d3d_project{}(vec4 value) {{ return value.xyz{}; }}\n", index,
                               stage.divisor ? std::format(" / value.{}", lanes[stage.divisor - 1u]) : "");
    }
    for (unsigned stage = 0; stage < texture_stages; ++stage) {
        if (!(parts.bump_stages & (1u << stage))) continue;
        bump_constants(stage);
        globals += std::format("vec2 d3d_bem{0}(vec2 value) {{ return d3d_bump{0}[0].xy * value.x + "
                               "d3d_bump{0}[0].zw * value.y; }}\n"
                               "float d3d_luminance{0}(float value) {{ return clamp(value * d3d_bump{0}[1].x + "
                               "d3d_bump{0}[1].y, 0.0, 1.0); }}\n", stage);
    }
    for (unsigned stage = 0; stage < texture_stages; ++stage) {
        if (parts.coordinates & (1u << stage)) varying(texcoord_varying + stage);
    }
    for (const auto& input : parts.inputs) {
        // ps_1_x texture registers are loaded by their own instructions.
        varying(input.location);
        if (input.centroid) centroid_ |= 1u << input.location;
        const auto suffix = mask_suffix(input.mask);
        const auto load = std::format("d3d_input{}{}", input.location, suffix);
        body_ += std::format("    {}{} = {};\n", input.name, suffix,
                             parts.model < 3 && input.location < 2 ? "clamp(" + load + ", 0.0, 1.0)" : load);
    }
    body_ += "    d3d_main();\n";
    std::string color = "vec4(0.0)";
    for (const auto& output : parts.outputs) {
        if (output.role == Role::depth) {
            body_ += std::format("    gl_FragDepth = clamp({}.x, 0.0, 1.0);\n", output.name);
        } else if (output.location == 0) {
            color = output.name;
        } else {
            outputs_ |= 1u << output.location;
            body_ += std::format("    d3d_output{} = {};\n", output.location, output.name);
        }
    }
    body_ += std::format("    vec4 color = {};\n", color);
    finish_color();
    auto result = assemble(globals + parts.globals + parts.body);
    return result;
}

shader::TextureCombiner decode(std::uint32_t packed) {
    shader::TextureCombiner result{static_cast<shader::TextureOp>(packed & 0xffu), {}};
    for (unsigned index = 0; index < 3; ++index) {
        result.args[index] = shader::decode_texture_argument((packed >> (8 * (index + 1))) & 0xffu);
    }
    return result;
}

BuiltProgram PixelSource::fixed_function() {
    using shader::TextureOp;
    using shader::TextureSource;
    constexpr auto source_bit = [](TextureSource source) { return 1u << static_cast<unsigned>(source); };
    const auto stages = std::span(key_.stages).first(key_.stage_count);

    varying(0);
    body_ += "    vec4 diffuse = d3d_input0;\n    vec4 current = diffuse;\n    vec4 temporary = vec4(0.0);\n";
    std::string combiners;
    std::uint32_t sources = 0;
    for (unsigned index = 0; index < stages.size(); ++index) {
        const auto& stage = stages[index];
        if (stage.shape) {
            sampler(index, stage.shape);
            varying(texcoord_varying + index);
            auto coordinates = std::format("d3d_input{}.xyz", texcoord_varying + index);
            if (stage.divisor) {
                coordinates += std::format(" / d3d_input{}.{}", texcoord_varying + index, lanes[stage.divisor - 1u]);
            }
            std::string scale;
            if (stage.bump) {
                const auto previous = index - 1;
                bump_constants(previous);
                coordinates += std::format(
                    " + vec3(d3d_bump{0}[0].xy * texel{0}.x + d3d_bump{0}[0].zw * texel{0}.y, 0.0)", previous);
                if (stage.bump == 2) {
                    scale =
                        std::format(" * clamp(texel{0}.z * d3d_bump{0}[1].x + d3d_bump{0}[1].y, 0.0, 1.0)", previous);
                }
            }
            body_ += std::format("    vec4 texel{0} = texture(d3d_s{0}, ({1}){2}){3};\n", index, coordinates,
                                 stage.shape == 1 ? ".xy" : "", scale);
        } else {
            body_ += std::format("    const vec4 texel{} = vec4(0.0, 0.0, 0.0, 1.0);\n", index);
        }

        auto color = decode(stage.color);
        const auto operation = static_cast<std::uint32_t>(color.operation);
        const bool bump = operation == 22 || operation == 23;
        const bool premodulate = operation == 17;
        if (premodulate) color.operation = TextureOp::select1;
        std::uint32_t used = 0;
        std::string rgb = "current";
        if (!bump) {
            used |= shader::combiner_inputs(color).sources;
            rgb = '(' + shader::combiner_expression(color) + ')';
            if (premodulate && index + 1 < stages.size() && stages[index + 1].shape) {
                rgb = std::format("({} * texel{})", rgb, index + 1);
            }
        }
        const auto* target = stage.temporary ? "temporary" : "current";
        std::string result;
        if (!stage.alpha) {
            result = std::format("        {} = clamp({}, 0.0, 1.0);\n", target, rgb);
        } else if ((stage.alpha & 0xffu) == 1) {
            result = std::format("        {}.rgb = clamp({}.rgb, 0.0, 1.0);\n", target, rgb);
        } else {
            auto alpha = decode(stage.alpha);
            const bool alpha_premodulate = (stage.alpha & 0xffu) == 17;
            if (alpha_premodulate) alpha.operation = TextureOp::select1;
            used |= shader::combiner_inputs(alpha).sources;
            auto value = '(' + shader::combiner_expression(alpha) + ").a";
            if (alpha_premodulate && index + 1 < stages.size() && stages[index + 1].shape) {
                value += std::format(" * texel{}.a", index + 1);
            }
            result = std::format("        {} = clamp(vec4({}.rgb, {}), 0.0, 1.0);\n", target, rgb, value);
        }
        combiners += "    {\n";
        if (used & source_bit(TextureSource::texture)) {
            combiners += std::format("        vec4 texel = texel{};\n", index);
        }
        if (used & source_bit(TextureSource::constant)) {
            block_.add(std::format("vec4 d3d_constant{}", index), Slot::stage_constant, 1, index);
            combiners += std::format("        vec4 stageConstant = d3d_constant{};\n", index);
        }
        combiners += result + "    }\n";
        sources |= used;
    }
    if (sources & source_bit(TextureSource::factor)) block_.add("vec4 textureFactor", Slot::texture_factor, 1);
    if (key_.specular || (sources & source_bit(TextureSource::specular))) {
        varying(1);
        body_ += "    vec4 specular = d3d_input1;\n";
    }
    body_ += combiners;
    body_ += key_.specular ? "    vec4 color = vec4(min(current.rgb + specular.rgb, 1.0), current.a);\n"
                           : "    vec4 color = current;\n";
    finish_color();
    return assemble({});
}

} // namespace

BuiltProgram reference_program(const Recipe& recipe) {
    const auto build = [&](auto source) {
        return recipe.bytecode.empty() ? source.fixed_function()
                                       : source.bytecode(shader::translate_d3d_parts(recipe.bytecode));
    };
    return recipe.stage == ProgramStage::vertex ? build(VertexSource(recipe.vertex)) : build(PixelSource(recipe.pixel));
}

} // namespace pirates::d3d9::detail
