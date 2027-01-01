#pragma once

#include "d3d9_renderer.hpp"

// Builds renderer programs from fixed-function state or D3D9 shader bytecode, and packs their constants.
// Implemented in d3d9_programs.cpp, which writes SPIR-V without a shader compiler.
namespace pirates::d3d9 {

using Vector4 = std::array<float, 4>;
using Matrix = std::array<float, 16>; // D3DMATRIX order: rows, used with row vectors.

struct Light { // D3DLIGHT9 field order.
    std::uint32_t type{3};
    Vector4 diffuse{1, 1, 1, 0};
    Vector4 specular{};
    Vector4 ambient{};
    std::array<float, 3> position{};
    std::array<float, 3> direction{0, 0, 1};
    float range{};
    float falloff{};
    float attenuation0{};
    float attenuation1{};
    float attenuation2{};
    float theta{};
    float phi{};
};

struct Material {
    Vector4 diffuse{};
    Vector4 ambient{};
    Vector4 specular{};
    Vector4 emissive{};
    float power{};
};

// Raw device registers, indexed by the D3D9 constant. The program builder alone decides which affect a key.
struct ProgramInputs {
    std::span<const std::uint32_t, 256> render_states;
    std::span<const std::array<std::uint32_t, 33>, texture_stages> stage_states;
    std::span<const SamplerState, pixel_samplers> samplers;
    std::span<const std::shared_ptr<Image>, pixel_samplers> textures;
    std::span<const VertexElement> elements;  // The whole declaration, with locations.
    bool pretransformed{};                    // The declaration has POSITIONT.
    std::uint32_t texcoord_sizes{};           // Two bits per set: components minus one.
    Viewport viewport;
    Matrix view;
    Matrix projection;
    std::span<const Matrix, 256> world;       // World matrices for indexed blending.
    std::span<const Matrix, texture_stages> texture_matrices;
    Material material;
    std::span<const Light> lights;            // Enabled lights only, at most eight.
    std::span<const Vector4, 6> clip_planes;
    std::span<const Vector4, 256> vertex_floats;
    std::span<const std::array<std::int32_t, 4>, 16> vertex_ints;
    std::uint32_t vertex_bools{};
    std::span<const Vector4, 224> pixel_floats;
    std::span<const std::array<std::int32_t, 4>, 16> pixel_ints;
    std::uint32_t pixel_bools{};
    std::shared_ptr<const std::vector<std::uint32_t>> vertex_shader; // Bytecode, or null for fixed function.
    std::shared_ptr<const std::vector<std::uint32_t>> pixel_shader;
    std::uint32_t primitive{}; // D3DPRIMITIVETYPE. Needed only while D3DRS_POINTSPRITEENABLE is set.
};

struct ProgramPair {
    ProgramRef vertex;
    ProgramRef pixel;
    std::vector<std::byte> vertex_constants;
    std::vector<std::byte> pixel_constants;
};

// Thread-compatible. Equal keys return the same ProgramRef.
class ProgramBuilder {
public:
    ProgramBuilder();
    ~ProgramBuilder();
    ProgramBuilder(const ProgramBuilder&) = delete;
    ProgramBuilder& operator=(const ProgramBuilder&) = delete;

    // Throws std::runtime_error naming the exact unsupported state.
    void build(const ProgramInputs& inputs, ProgramPair& result);
    [[nodiscard]] ProgramPair build(const ProgramInputs& inputs) {
        ProgramPair result;
        build(inputs, result);
        return result;
    }
    // Packs the constants again for the programs of the last build, where only what constants hold has changed since:
    // world and view transforms, the material, clip planes, shader constants and, without a programmable stage, the
    // viewport's place. With vertex_only the pixel program's stay.
    void update_constants(const ProgramInputs& inputs, bool vertex_only, ProgramPair& result);
    // Checks bytecode at creation time without a draw. Returns false for unsupported or malformed code.
    [[nodiscard]] bool accepts_shader(ProgramStage stage, std::span<const std::uint32_t> bytecode) const;

    // Everything needed to make this session's programs again, for a file. load makes them, so that later builds find
    // them ready, and returns their number; damaged bytes or those of another version are ignored.
    [[nodiscard]] std::vector<std::byte> save() const;
    std::size_t load(std::span<const std::byte> saved);
    // Likewise those of the fixed function that the game is known to draw with (tools/known_programs.py).
    std::size_t load_known();
    // A program made or loaded before, by Program::identity, or null. With it a saved pipeline finds its programs.
    [[nodiscard]] ProgramRef find(std::uint64_t identity) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// And the pipelines they are drawn with, as Renderer::save_pipelines has them after its mark.
[[nodiscard]] std::span<const std::uint32_t> known_pipeline_words();

} // namespace pirates::d3d9
