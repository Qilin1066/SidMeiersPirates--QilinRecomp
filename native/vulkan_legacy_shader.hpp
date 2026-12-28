#pragma once

#include "fixed_function_shader.hpp"
#include "vulkan_smoke.hpp"

namespace pirates::smoke {

struct LegacyShaderModule {
    shader::Stage stage;
    vk::raii::ShaderModule module;
};

[[nodiscard]] LegacyShaderModule create_d3d_shader(const vk::raii::Device& device,
                                                   std::span<const std::uint32_t> bytecode,
                                                   const DebugUtils& debug = DebugUtils{},
                                                   std::string_view label = {});
[[nodiscard]] LegacyShaderModule create_fixed_function_shader(const vk::raii::Device& device,
                                                              const shader::FixedFunctionState& state,
                                                              const DebugUtils& debug = DebugUtils{},
                                                              std::string_view label = {});

} // namespace pirates::smoke
