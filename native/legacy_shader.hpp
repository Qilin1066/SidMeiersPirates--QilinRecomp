#pragma once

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
[[nodiscard]] std::vector<std::uint32_t> compile_spirv(const ShaderSource& source);
void validate_spirv(std::span<const std::uint32_t> words);

} // namespace pirates::shader
