#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace pirates::shader {

enum class Stage { vertex, fragment };

struct ShaderSource {
    Stage stage;
    std::string glsl;
};

[[nodiscard]] ShaderSource translate_d3d(std::span<const std::uint32_t> words);

enum class SamplerShape : std::uint8_t { flat, cube, volume };

// Varyings 0 and 1 are COLOR0/1, 2 to 9 are TEXCOORD0 to 7 and 10 is fog. 11 to 15 hold shader model 3 extras.
inline constexpr unsigned fog_varying = 10;

// A register that links a translated program to its stage interface.
struct D3dVariable {
    enum class Role : std::uint8_t { attribute, varying, position, point_size, color, depth };
    Role role{};
    std::string name;
    unsigned location{}; // Varying or color output.
    unsigned usage{};    // Attribute semantic.
    unsigned index{};
    unsigned mask{15};
    bool centroid{};
};

// The state-independent part of a vs_1_1 to vs_3_0 or ps_1_1 to ps_3_0 shader, for a caller that owns the interface.
// The caller declares d3d_c (vec4 array), d3d_i (ivec4 array), d3d_b (uvec4), samplers d3d_sN and inputs d3d_inputN,
// loads the inputs, calls d3d_main() and stores the outputs. A ps_1_x shader also needs, for stage N:
//   vec3 d3d_projectN(vec4) and vec4 d3d_lookupN(vec3) for each sampler, and
//   vec2 d3d_bemN(vec2) and float d3d_luminanceN(float) for each bump stage.
struct D3dProgramParts {
    Stage stage{};
    unsigned model{};
    unsigned minor{};
    std::vector<D3dVariable> inputs{};
    std::vector<D3dVariable> outputs{};
    std::string globals{}; // Registers and helper functions.
    std::string body{};    // d3d_main and subroutines.
    unsigned float_constants{};
    unsigned int_constants{};
    bool bool_constants{};
    std::uint32_t samplers{};
    std::array<SamplerShape, 16> shapes{}; // Meaningful from shader model 2. Earlier models sample any shape.
    std::uint32_t coordinates{};           // ps_1_x: texture coordinate sets read.
    std::uint32_t bump_stages{};
};

[[nodiscard]] D3dProgramParts translate_d3d_parts(std::span<const std::uint32_t> words);
[[nodiscard]] std::vector<std::uint32_t> compile_spirv(const ShaderSource& source);
void validate_spirv(std::span<const std::uint32_t> words);

} // namespace pirates::shader
