// D3D9 shader bytecode (vs_1_1 to vs_3_0, ps_1_1 to ps_3_0) as SPIR-V
// functions. Internal to the program builder, which owns the interface.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "d3d9_code.hpp"

namespace pirates::d3d9::detail {

// A register that links a shader to its stage interface.
struct ShaderVariable {
    enum class Role : std::uint8_t { attribute, varying, position, point_size, color, depth };
    Role role{};
    std::uint32_t reg{};      // For ShaderCode::load and store.
    std::uint32_t location{}; // Varying or color output.
    std::uint32_t usage{};    // Attribute semantic.
    std::uint32_t index{};
    std::uint32_t mask{15};
    bool centroid{};
};

struct ShaderInfo {
    ProgramStage stage{};
    std::uint32_t model{};
    std::uint32_t minor{};
    std::vector<ShaderVariable> inputs;
    std::vector<ShaderVariable> outputs;
    std::uint32_t float_constants{};
    std::uint32_t int_constants{};
    bool bool_constants{};
    std::uint32_t samplers{};
    std::array<ImageKind, pixel_samplers> shapes{}; // From shader model 2. Earlier models sample any shape.
    std::uint32_t coordinates{};                    // ps_1_x: texture coordinate sets read.
    std::uint32_t bump_stages{};
};

// What the code uses from its program. Members are those of `block`.
struct ShaderLinks {
    Uniforms* block{};
    std::uint32_t bools{};
    std::uint32_t ints{};
    std::uint32_t floats{};
    std::array<std::uint32_t, texture_stages> bumps{};
    std::function<Val(std::uint32_t)> input; // An interpolated varying, by location.
    struct Sampler {
        Id variable{};
        ImageKind kind{};
        std::uint32_t divisor{}; // ps_1_x: one-based component that divides the coordinate, or zero.
    };
    std::array<Sampler, pixel_samplers> samplers{};
    bool fine{}; // ps_1_x: flat textures by Code::sample_fine.
};

class ShaderCode {
public:
    // Writes the shader's functions. Throws std::invalid_argument for unsupported or malformed bytecode.
    ShaderCode(Code& code, std::span<const std::uint32_t> bytecode, ShaderLinks links);
    ~ShaderCode();
    ShaderCode(const ShaderCode&) = delete;
    ShaderCode& operator=(const ShaderCode&) = delete;

    [[nodiscard]] const ShaderInfo& info() const;
    void store(std::uint32_t reg, std::uint32_t mask, Val value);
    [[nodiscard]] Val load(std::uint32_t reg);
    // Sets the registers that hold the pixel position and face, and calls the shader.
    void run();

private:
    class Translator;
    std::unique_ptr<Translator> translator_;
};

// Checks bytecode without a program. Throws std::invalid_argument.
[[nodiscard]] ShaderInfo inspect_shader(std::span<const std::uint32_t> bytecode);

} // namespace pirates::d3d9::detail
