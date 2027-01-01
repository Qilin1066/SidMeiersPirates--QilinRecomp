// Internal to the program builder (d3d9_programs.cpp) and its tests: the state
// keys, the uniform block layout and the recipe a program is made from.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "d3d9_programs.hpp"

namespace pirates::d3d9::detail {

enum class FogMode : std::uint8_t {
    none = 0,   // Pixel: no fog. Vertex: a factor of one.
    exp = 1,
    exp2 = 2,
    linear = 3,
    vertex = 4, // Pixel: interpolated factor. Vertex: taken from the specular alpha.
};

// Varying bits: 0 and 1 are colors, 2 to 9 are texture coordinates, 10 is the fog factor, 11 to 15 hold shader
// model 3 extras.
inline constexpr std::uint32_t texcoord_varying = 2;
inline constexpr std::uint32_t fog_varying = 10;

// Attribute locations that two usages share (attribute_location in d3d9_renderer.hpp).
inline constexpr std::uint32_t weight_location = 1;      // BLENDWEIGHT and COLOR2
inline constexpr std::uint32_t point_size_location = 15; // BINORMAL and PSIZE
inline constexpr std::uint8_t usage_point_size = 4;      // D3DDECLUSAGE_PSIZE

struct TexcoordKey {
    std::uint8_t generation{}; // D3DTSS_TCI_* >> 16.
    std::uint8_t source{};     // Attribute set.
    std::uint8_t size{};       // Components in the attribute; zero if it is missing.
    std::uint8_t count{};      // Transformed components; zero without a transform.
    std::uint8_t divisor{};    // One-based component that moves to w for a projected lookup.
    bool operator==(const TexcoordKey&) const = default;
};

struct VertexKey {
    std::uint32_t shader{}; // Zero selects the fixed function.
    std::uint32_t varyings{};
    std::uint8_t clip_planes{};
    std::uint8_t pretransformed{};
    std::uint8_t lighting{};
    std::uint8_t normal{};
    std::uint8_t normalize{};
    std::uint8_t local_viewer{};
    std::uint8_t specular{};
    std::uint8_t color0{};
    std::uint8_t color1{};
    std::array<std::uint8_t, 4> sources{}; // Diffuse, ambient, specular, emissive: D3DMATERIALCOLORSOURCE.
    FogMode fog{};
    std::uint8_t range_fog{};
    std::uint8_t matrices{}; // Blended world matrices; zero without blending.
    std::uint8_t indexed{};
    std::uint8_t packed_indices{}; // BLENDINDICES is a D3DCOLOR.
    std::uint8_t point_scale{};
    std::array<TexcoordKey, texture_stages> texcoords{};
    std::uint8_t vertex_point_size{}; // The size of a point comes from a PSIZE element.
    // Bytecode: inputs at a shared location that the declaration gives to the other usage, so that they read
    // (0, 0, 0, 1). Bit 0 is weight_location, bit 1 point_size_location.
    std::uint8_t absent{};
    std::array<std::uint8_t, 3> reserved{};
    bool operator==(const VertexKey&) const = default;
};
static_assert(std::has_unique_object_representations_v<VertexKey>);

struct StageKey {
    std::uint32_t color{}; // Operation, ARG1, ARG2, ARG0 from the low byte up. Unused arguments are zero.
    std::uint32_t alpha{}; // Zero if the color result also defines alpha.
    std::uint8_t shape{};  // ImageKind plus one, or zero without a texture read.
    std::uint8_t divisor{};
    std::uint8_t bump{};   // 1: coordinates perturbed by the previous stage. 2: with luminance.
    std::uint8_t temporary{};
    bool operator==(const StageKey&) const = default;
};

struct PixelKey {
    std::uint32_t shader{};
    FogMode fog{};
    std::uint8_t fog_w{};
    std::uint8_t alpha_function{}; // D3DCMPFUNC, or zero without a test.
    std::uint8_t flat{};
    std::uint8_t specular{};
    std::uint8_t srgb{};
    std::uint8_t sprite{};
    std::uint8_t stage_count{};
    std::array<StageKey, texture_stages> stages{};
    bool operator==(const PixelKey&) const = default;
};
static_assert(std::has_unique_object_representations_v<PixelKey>);

// D3DTEXTUREOP: the arguments each operation reads (1: ARG1, 2: ARG2, 4: ARG0); 0xff is unsupported.
inline constexpr std::array<std::uint8_t, 27> operation_arguments{
    0xff, 0, 1, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 1, 3, 3, 3, 3, 0, 0, 3, 7, 7,
};
constexpr bool is_bump(std::uint32_t operation) noexcept { return operation == 22 || operation == 23; }

// Packing steps of a uniform block. Each writes whole vec4 registers at its offset.
enum class Slot : std::uint8_t {
    viewport,       // 1/width, 1/height, point size, 0.
    pretransform,   // Scale and offset from target pixels to clip space; the offset w is the point size.
    clip_planes,    // For clip space positions.
    eye_planes,     // For eye space positions.
    world_view_projection,
    world_view,
    normal,
    world,          // First count/3 world matrices.
    view,
    projection,
    point_scale,    // Scale factors, size times viewport height; the size limits and the viewport height.
    fog,            // End, 1/(end - start), density, 0.
    lighting,       // Global ambient and light count, material, power, and eight lights.
    texture_matrix, // Of stage `first`.
    floats,
    ints,
    bools,
    output,         // Fog color and alpha reference.
    texture_factor,
    stage_constant, // Of stage `first`.
    bump,           // Matrix and luminance of stage `first`.
    motion_scale,   // Program::motion.
};
inline constexpr std::uint32_t light_registers = 6;
inline constexpr std::uint32_t lighting_registers = 6 + 8 * light_registers;

struct Segment {
    Slot slot{};
    std::uint16_t first{};
    std::uint16_t count{}; // Registers.
    std::uint32_t offset{}; // Bytes.
    bool operator==(const Segment&) const = default;
};

struct BuiltProgram {
    std::shared_ptr<Program> program;
    std::vector<Segment> segments;
    std::uint32_t varyings{}; // Pixel: varyings read.
};

struct ShaderInfo;

// Bytecode is empty, and its info null, for the fixed function.
[[nodiscard]] BuiltProgram build_vertex_program(const VertexKey& key, std::span<const std::uint32_t> bytecode,
                                                const ShaderInfo* info);
[[nodiscard]] BuiltProgram build_pixel_program(const PixelKey& key, std::span<const std::uint32_t> bytecode,
                                               const ShaderInfo* info);

// Program::motion of the program with that key. Null where the key has none.
[[nodiscard]] std::shared_ptr<Program> build_motion_vertex_program(const VertexKey& key,
                                                                   std::span<const std::uint32_t> bytecode,
                                                                   const ShaderInfo* info);
// `varyings` are those that the program reads.
[[nodiscard]] std::shared_ptr<Program> build_motion_pixel_program(const PixelKey& key,
                                                                  std::span<const std::uint32_t> bytecode,
                                                                  const ShaderInfo* info, std::uint32_t varyings,
                                                                  bool covering);

// Program::fine of the program with that key. Null for a shader model that samples by itself.
[[nodiscard]] std::shared_ptr<Program> build_fine_pixel_program(const PixelKey& key,
                                                                std::span<const std::uint32_t> bytecode,
                                                                const ShaderInfo* info);

// All that a program is made from, without the numbers of one session: its key, with 1 for the shader, and the
// bytecode.
struct Recipe {
    ProgramStage stage{};
    VertexKey vertex;
    PixelKey pixel;
    std::vector<std::uint32_t> bytecode;
    std::uint64_t identity{}; // Program::identity of the result.
};
// The recipes in saved bytes (ProgramBuilder::save), or none if those are damaged or of another version.
[[nodiscard]] std::optional<std::vector<Recipe>> recipes(std::span<const std::byte> saved);

} // namespace pirates::d3d9::detail
