#pragma once

#include "d3d9_programs.hpp"

#include <bitset>
#include <map>
#include <set>

// Host-side D3D9 device registers, state blocks, vertex formats and image memory layouts. No guest ABI here.
namespace pirates::d3d9 {

struct FormatInfo {
    std::uint32_t block_bytes{};  // Bytes per texel, or per 4x4 block.
    std::uint32_t block_extent{1};
    bool depth{};
    bool stencil{};
    bool alpha{};
};
[[nodiscard]] std::optional<FormatInfo> format_info(std::uint32_t format) noexcept;
struct LevelLayout {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t depth{};
    std::uint32_t row_pitch{};   // D3D9 lock pitch: rows are aligned to four bytes.
    std::uint32_t slice_pitch{};
    std::size_t bytes{};
};
[[nodiscard]] std::uint32_t full_mip_count(std::uint32_t width, std::uint32_t height, std::uint32_t depth) noexcept;
[[nodiscard]] std::optional<LevelLayout> level_layout(const ImageDesc& description, std::uint32_t level) noexcept;

struct DeclarationElement { // D3DVERTEXELEMENT9
    std::uint16_t stream{};
    std::uint16_t offset{};
    std::uint8_t type{};
    std::uint8_t method{};
    std::uint8_t usage{};
    std::uint8_t usage_index{};
    bool operator==(const DeclarationElement&) const = default;
};
struct VertexLayout {
    std::vector<DeclarationElement> declaration; // Without the end marker.
    std::vector<VertexElement> elements;         // Elements with a program location.
    std::array<std::uint32_t, vertex_streams> minimum_strides{};
    std::uint32_t texcoord_sizes{};
    bool pretransformed{};
};
[[nodiscard]] std::optional<VertexLayout> layout_from_fvf(std::uint32_t fvf);
[[nodiscard]] std::optional<VertexLayout> layout_from_declaration(std::span<const DeclarationElement> elements);
[[nodiscard]] std::uint32_t fvf_stride(std::uint32_t fvf) noexcept;
// Vertex or index count for a D3DPRIMITIVETYPE. Nullopt for an invalid type or an overflowing count.
[[nodiscard]] std::optional<std::uint32_t> element_count(std::uint32_t primitive, std::uint32_t primitives) noexcept;

// Everything a state block can capture. Resource references are opaque guest identities owned by the front end.
struct StreamBinding {
    std::uint32_t buffer{};
    std::uint32_t offset{};
    std::uint32_t stride{};
    std::uint32_t frequency{1};
};
struct LightSlot {
    Light light{};
    bool enabled{};
};
struct Registers {
    std::array<std::uint32_t, 256> render_states{};
    std::array<std::array<std::uint32_t, 33>, texture_stages> stage_states{};
    std::array<SamplerState, pixel_samplers> samplers{};
    std::array<std::array<std::uint32_t, 14>, 21> sampler_registers{}; // Raw values, including vertex samplers.
    std::array<std::uint32_t, 21> textures{};
    Matrix view{};
    Matrix projection{};
    std::array<Matrix, 256> world{};
    std::array<Matrix, texture_stages> texture_matrices{};
    Viewport viewport{};
    Rect scissor{};
    Material material{};
    std::map<std::uint32_t, LightSlot> lights{};
    std::array<Vector4, 6> clip_planes{};
    std::array<Vector4, 256> vertex_floats{};
    std::array<std::array<std::int32_t, 4>, 16> vertex_ints{};
    std::uint32_t vertex_bools{};
    std::array<Vector4, 224> pixel_floats{};
    std::array<std::array<std::int32_t, 4>, 16> pixel_ints{};
    std::uint32_t pixel_bools{};
    std::array<StreamBinding, vertex_streams> streams{};
    std::uint32_t indices{};
    std::uint32_t declaration{}; // Zero if fvf is active.
    std::uint32_t fvf{};
    std::uint32_t vertex_shader{};
    std::uint32_t pixel_shader{};
};
[[nodiscard]] Registers default_registers(bool automatic_depth);

// Setters validate like D3D9 and return an HRESULT. Unknown but harmless registers are stored, not rejected.
[[nodiscard]] std::uint32_t set_render_state(Registers& registers, std::uint32_t state, std::uint32_t value);
[[nodiscard]] std::uint32_t set_stage_state(Registers& registers, std::uint32_t stage, std::uint32_t state,
                                            std::uint32_t value);
[[nodiscard]] std::uint32_t set_sampler_state(Registers& registers, std::uint32_t sampler, std::uint32_t state,
                                              std::uint32_t value);
// Returns null for an invalid D3DTRANSFORMSTATETYPE.
[[nodiscard]] Matrix* transform_register(Registers& registers, std::uint32_t transform) noexcept;
[[nodiscard]] OutputState output_state(const Registers& registers, bool has_depth, bool has_stencil);

// The registers a recorded state block holds. The front end marks each valid Set call while recording.
struct RegisterMask {
    std::bitset<256> render_states;
    std::array<std::bitset<33>, texture_stages> stage_states;
    std::array<std::bitset<14>, 21> sampler_registers;
    std::bitset<21> textures;
    bool view{};
    bool projection{};
    std::bitset<256> world;
    std::bitset<texture_stages> texture_matrices;
    bool viewport{};
    bool scissor{};
    bool material{};
    std::set<std::uint32_t> lights;
    std::set<std::uint32_t> light_enables;
    std::bitset<6> clip_planes;
    std::bitset<256> vertex_floats;
    std::bitset<16> vertex_ints;
    std::bitset<16> vertex_bools;
    std::bitset<224> pixel_floats;
    std::bitset<16> pixel_ints;
    std::bitset<16> pixel_bools;
    std::bitset<vertex_streams> streams;
    std::bitset<vertex_streams> stream_frequencies;
    bool indices{};
    bool vertex_format{}; // FVF and declaration are one register.
    bool vertex_shader{};
    bool pixel_shader{};
};

// D3DSBT_ALL, D3DSBT_PIXELSTATE and D3DSBT_VERTEXSTATE, or a recorded set.
class StateBlock {
public:
    StateBlock(std::uint32_t type, const Registers& registers);
    // Holds the registers set between Begin/EndStateBlock, including those set to an unchanged value.
    StateBlock(const RegisterMask& recorded, const Registers& values);
    void capture(const Registers& registers);
    void apply(Registers& registers) const;
    // Resource identities held by this block, for front-end reference counting.
    [[nodiscard]] std::vector<std::uint32_t> references() const;
    [[nodiscard]] const RegisterMask& mask() const noexcept;
    ~StateBlock();
    StateBlock(StateBlock&&) noexcept;
    StateBlock& operator=(StateBlock&&) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::d3d9
