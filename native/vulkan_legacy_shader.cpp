#include "vulkan_legacy_shader.hpp"

namespace pirates::smoke {

LegacyShaderModule create_d3d_shader(const vk::raii::Device& device, std::span<const std::uint32_t> bytecode,
                                     const DebugUtils& debug, std::string_view label) {
    const auto source = shader::translate_d3d(bytecode);
    const auto words = shader::compile_spirv(source);
    const auto default_label = source.stage == shader::Stage::vertex ? "D3D9 vertex shader" : "D3D9 pixel shader";
    return {source.stage, create_shader_module(device, words, debug, label.empty() ? default_label : label)};
}

LegacyShaderModule create_fixed_function_shader(const vk::raii::Device& device,
                                                const shader::FixedFunctionState& state,
                                                const DebugUtils& debug, std::string_view label) {
    const auto words = shader::compile_fixed_function_spirv(state);
    const auto shader_label = label.empty() ? "D3D9 texture stages" : label;
    return {shader::Stage::fragment, create_shader_module(device, *words, debug, shader_label)};
}

} // namespace pirates::smoke
