#pragma once

#include "legacy_shader.hpp"

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace pirates::shader {

// The values agree with the corresponding D3DTEXTUREOP constants.
enum class TextureOp : std::uint32_t {
    disable = 1,
    select1 = 2,
    select2 = 3,
    modulate = 4,
    modulate2x = 5,
    modulate4x = 6,
    add = 7,
    add_signed = 8,
    add_signed2x = 9,
    subtract = 10,
    add_smooth = 11,
    blend_diffuse_alpha = 12,
    blend_texture_alpha = 13,
    blend_factor_alpha = 14,
    blend_texture_alpha_pm = 15,
    blend_current_alpha = 16,
    modulate_alpha_add_color = 18,
    modulate_color_add_alpha = 19,
    modulate_inv_alpha_add_color = 20,
    modulate_inv_color_add_alpha = 21,
    dot_product3 = 24,
    multiply_add = 25,
    lerp = 26,
};

// These are the unmodified D3DTA values.
enum class TextureSource : std::uint32_t {
    diffuse = 0,
    current = 1,
    texture = 2,
    factor = 3,
    specular = 4,
    temp = 5,
    constant = 6,
};

struct TextureArgument {
    TextureSource source = TextureSource::current;
    bool complement = false;
    bool alpha_replicate = false;
};

struct TextureCombiner {
    TextureOp operation = TextureOp::disable;
    // Ordered as D3DTSS_*ARG1, D3DTSS_*ARG2, D3DTSS_*ARG0.
    std::array<TextureArgument, 3> args{};
};

struct TextureStage {
    TextureCombiner color;
    TextureCombiner alpha{TextureOp::select1, {}};
    std::uint32_t texcoord = 0;
    TextureSource result = TextureSource::current;
    std::array<float, 4> constant{1, 1, 1, 1};
    bool texture_bound = true;
};

struct FixedFunctionState {
    std::vector<TextureStage> stages;
    std::array<float, 4> texture_factor{1, 1, 1, 1};
    bool diffuse_input = true;
    bool specular_input = false;
};

// Decodes one D3DTA_* token, including complement and alpha replicate.
[[nodiscard]] TextureArgument decode_texture_argument(std::uint32_t value);

// What one combiner reads. Argument bits are ARG1, ARG2 and ARG0; source bit n is TextureSource n.
struct CombinerInputs {
    unsigned arguments = 0;
    unsigned sources = 0;
};
[[nodiscard]] CombinerInputs combiner_inputs(const TextureCombiner& combiner);
// A vec4 GLSL expression over diffuse, current, texel, textureFactor, specular, temporary and stageConstant.
[[nodiscard]] std::string combiner_expression(const TextureCombiner& combiner);

// Combines fragment varyings from COLOR0/1 (locations 0/1) and TEXCOORDn
// (location 2+n). Each active 2D sampler is in set 0 at its stage index.
[[nodiscard]] ShaderSource translate_fixed_function(const FixedFunctionState& state);

using FixedFunctionSpirv = std::shared_ptr<const std::vector<std::uint32_t>>;

// Reuses validated bytecode for up to 32 normalized shader sources.
[[nodiscard]] FixedFunctionSpirv compile_fixed_function_spirv(const FixedFunctionState& state);
[[nodiscard]] FixedFunctionState parse_fixed_function(const nlohmann::json& document);

} // namespace pirates::shader
