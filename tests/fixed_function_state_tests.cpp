#include "fixed_function_shader.hpp"

#include <cstdio>
#include <limits>
#include <stdexcept>

namespace {

using namespace pirates::shader;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void require_variation(const FixedFunctionState& first, const FixedFunctionState& second, const char* message) {
    const auto left = translate_fixed_function(first);
    const auto right = translate_fixed_function(second);
    require(left.glsl != right.glsl && compile_spirv(left) != compile_spirv(right), message);
}

void require_invalid(const FixedFunctionState& state) {
    try {
        static_cast<void>(translate_fixed_function(state));
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("Normalization accepted an invalid fixed-function color");
}

void verify() {
    const TextureStage diffuse{.color = {TextureOp::select1, {TextureArgument{TextureSource::diffuse}}}};
    const FixedFunctionState baseline{.stages = {diffuse}};
    auto inactive = baseline;
    inactive.texture_factor = {0.25f, 0.5f, 0.75f, 1.0f};
    inactive.stages.front().constant = {0.75f, 0.5f, 0.25f, 0.0f};
    inactive.stages.front().texcoord = 7;
    inactive.stages.front().color.args[1] = {TextureSource::factor, true, true};
    inactive.stages.front().color.args[2] = {TextureSource::constant};
    inactive.stages.push_back({});
    inactive.stages.push_back({.color = {TextureOp::select1, {TextureArgument{TextureSource::texture}}}});
    require(translate_fixed_function(baseline).glsl == translate_fixed_function(inactive).glsl,
            "Inactive factor, stage constants, texcoord, arguments or stages changed the shader key");

    auto explicit_factor = baseline;
    explicit_factor.stages.front().alpha.args[0] = {TextureSource::factor};
    auto changed_factor = explicit_factor;
    changed_factor.texture_factor = inactive.texture_factor;
    changed_factor.texture_factor[3] = 0.25f;
    require_variation(explicit_factor, changed_factor, "An explicit factor argument did not change compiled SPIR-V");

    auto implicit_factor = baseline;
    implicit_factor.stages.front().color = {
        TextureOp::blend_factor_alpha, {TextureArgument{TextureSource::diffuse}, TextureArgument{TextureSource::specular}},
    };
    auto changed_blend = implicit_factor;
    changed_blend.texture_factor[3] = 0.5f;
    require_variation(implicit_factor, changed_blend, "Implicit factor alpha did not change compiled SPIR-V");

    auto stage_constant = baseline;
    stage_constant.stages.front().color.args[0] = {TextureSource::constant};
    auto changed_constant = stage_constant;
    changed_constant.stages.front().constant = inactive.stages.front().constant;
    require_variation(stage_constant, changed_constant, "A used texture-stage constant did not change compiled SPIR-V");

    auto dot = baseline;
    dot.stages.front().color.operation = TextureOp::dot_product3;
    auto ignored_alpha = dot;
    ignored_alpha.stages.front().alpha = {
        TextureOp::blend_factor_alpha, {TextureArgument{TextureSource::constant}, TextureArgument{TextureSource::factor}},
    };
    ignored_alpha.stages.front().constant = inactive.stages.front().constant;
    ignored_alpha.texture_factor = inactive.texture_factor;
    require(translate_fixed_function(dot).glsl == translate_fixed_function(ignored_alpha).glsl,
            "DOTPRODUCT3 alpha state changed the shader key");

    auto texture = baseline;
    texture.stages.front().color.args[0] = {TextureSource::texture};
    auto changed_texcoord = texture;
    changed_texcoord.stages.front().texcoord = 7;
    require_variation(texture, changed_texcoord, "A used texture coordinate did not change compiled SPIR-V");

    auto invalid = baseline;
    invalid.texture_factor[0] = std::numeric_limits<float>::quiet_NaN();
    require_invalid(invalid);
    invalid = baseline;
    invalid.stages.front().constant[0] = 2.0f;
    require_invalid(invalid);
}

} // namespace

int main() {
    try {
        verify();
        std::puts("PASS: fixed-function source equivalence, live state variants, and preserved validation");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
