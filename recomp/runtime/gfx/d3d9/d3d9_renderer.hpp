#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

// The contract between the full D3D9 device front end and its renderer. Values named after D3D9 enumerations
// carry the unmodified D3D9 constants. Results are raw 32-bit HRESULTs unless stated otherwise.
namespace pirates::d3d9 {

// No format of the guest's: 10 bits a color and no alpha, for what it draws into with fewer.
inline constexpr std::uint32_t fine_color_format = 0x30315851; // 'QX10'

inline constexpr std::size_t texture_stages = 8;
inline constexpr std::size_t pixel_samplers = 16;
inline constexpr std::size_t vertex_streams = 16;
inline constexpr std::size_t render_targets = 4;

struct Rect {
    std::int32_t left{};
    std::int32_t top{};
    std::int32_t right{};
    std::int32_t bottom{};
    bool operator==(const Rect&) const = default;
};

// ---- Images

enum class ImageKind : std::uint8_t { flat, cube, volume };

struct ImageDesc {
    ImageKind kind{ImageKind::flat};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t depth{1};
    std::uint32_t levels{1}; // Never zero here. The front end resolves a full chain.
    std::uint32_t format{}; // D3DFORMAT
    bool render_target{};
    bool depth_stencil{};
    bool operator==(const ImageDesc&) const = default;
};

class Image {
public:
    virtual ~Image() = default;
    [[nodiscard]] virtual const ImageDesc& description() const noexcept = 0;
    // The renderer that it belongs to, if that tells its own by it.
    [[nodiscard]] const void* maker() const noexcept { return maker_; }

protected:
    Image() = default;
    explicit Image(const void* maker) noexcept : maker_(maker) {}

private:
    const void* maker_{};
};

// One subresource. face is zero unless the image is a cube.
struct ImageView {
    std::shared_ptr<Image> image;
    std::uint32_t level{};
    std::uint32_t face{};
    explicit operator bool() const noexcept { return static_cast<bool>(image); }
    bool operator==(const ImageView&) const = default;
};

// ---- Shader programs

enum class ProgramStage : std::uint8_t { vertex, pixel };

// Vertex attribute locations are fixed by D3DDECLUSAGE and usage index. Nullopt means unsupported.
// COLOR2, which the terrain shaders read, shares a location with BLENDWEIGHT to stay within the 16 that Vulkan
// guarantees, and PSIZE one with BINORMAL. VertexElement::usage tells them apart: an element of the other usage reads
// as a missing attribute. The program builder rejects a declaration that gives a program two elements at a location.
[[nodiscard]] constexpr std::optional<std::uint32_t> attribute_location(std::uint32_t usage,
                                                                        std::uint32_t index) noexcept {
    constexpr std::uint32_t texcoord_first = 7;
    switch (usage) {
    case 0: return index ? std::nullopt : std::optional{0u};                       // POSITION
    case 1: return index ? std::nullopt : std::optional{1u};                       // BLENDWEIGHT
    case 2: return index ? std::nullopt : std::optional{2u};                       // BLENDINDICES
    case 3: return index ? std::nullopt : std::optional{3u};                       // NORMAL
    case 4: return index ? std::nullopt : std::optional{15u};                      // PSIZE
    case 5: return index < 8 ? std::optional{texcoord_first + index} : std::nullopt; // TEXCOORD
    case 6: return index ? std::nullopt : std::optional{4u};                       // TANGENT
    case 7: return index ? std::nullopt : std::optional{15u};                      // BINORMAL
    case 9: return index ? std::nullopt : std::optional{0u};                       // POSITIONT
    case 10: return index < 2 ? std::optional{5u + index} : index == 2 ? std::optional{1u} // COLOR
                                                                       : std::nullopt;
    default: return std::nullopt;
    }
}

// Where a program's uniform block has what: `slot` is the program builder's own (detail::Slot, d3d9_program_keys.hpp).
struct ConstantSlot {
    std::uint8_t slot{};
    std::uint16_t first{};
    std::uint16_t count{}; // Registers.
    std::uint32_t offset{}; // Bytes.
};

// SPIR-V with entry point "main". All resources are in descriptor set zero:
//   binding 0: uniform buffer with the vertex program constants
//   binding 1: uniform buffer with the pixel program constants
//   binding 2 + n: combined image sampler for pixel sampler n
// A D3DCOLOR attribute reaches the program as RGBA. A program that reads an attribute the declaration lacks
// gets (0, 0, 0, 1); a missing COLOR0 is (1, 1, 1, 1). The renderer supplies these through constant bindings.
//
// Vertex programs write Vulkan clip space: y is flipped in the program, z covers 0..w, and the half-pixel
// offset of D3D9 is applied from the viewport constants. Programs emit gl_ClipDistance only if clip_distances.
struct Program {
    ProgramStage stage{};
    std::vector<std::uint32_t> spirv{};
    std::uint32_t constant_bytes{};     // Size of the uniform block; zero if it is absent.
    std::uint32_t attribute_mask{};     // Vertex: bit n is set if location n is read.
    std::uint32_t sampler_mask{};       // Pixel: bit n is set if sampler n is read.
    std::array<ImageKind, pixel_samplers> sampler_kinds{};
    std::uint32_t clip_distances{};
    std::uint64_t identity{};           // The same in every session for the same program.
    std::vector<ConstantSlot> layout{};   // No part of the identity.

    // The same program for a motion image, which holds how far back each pixel's point was in the picture before.
    // Vertex: it places a point as this program does, with the block that this one takes, followed by those parts of
    // the last picture's that it lists after this layout's, and a register of slot motion_scale: half the viewport in
    // the image's pixels (y negative), the square of the farthest motion, and 0. place_before is the attribute with
    // the last picture's position. Pixel: it discards what this program discards and, if covering, what it leaves
    // less than half covered; the constants and textures are this one's, or none if constant_bytes is zero.
    // Null where there is none. Made when it is first asked for.
    std::function<std::shared_ptr<const Program>(bool covering)> motion{};
    std::uint8_t place_before{0xff};

    // Pixel: the same program, but where a flat texture is enlarged it is drawn with a wider filter, whose edges are
    // smooth and narrow. It takes the same constants. Null where there is none. Made when it is first asked for.
    std::function<std::shared_ptr<const Program>()> fine{};
};
using ProgramRef = std::shared_ptr<const Program>; // Programs are cached; the pointer is a pipeline key.

// ---- Draws

struct VertexElement {
    std::uint8_t stream{};
    std::uint16_t offset{};
    std::uint8_t type{};  // D3DDECLTYPE
    std::uint8_t location{};
    std::uint8_t usage{}; // D3DDECLUSAGE. Zero also means unknown.
    bool operator==(const VertexElement&) const = default;
};

struct VertexStream {
    std::span<const std::byte> bytes; // Starts at the stream offset. Valid only during the draw call.
    std::uint32_t stride{};
    std::uint64_t identity{};  // Zero for transient data, otherwise a unique buffer id.
    std::uint64_t revision{};  // Changes on every write to that buffer.
    std::uint32_t offset{};    // The stream offset within that buffer.
};

struct StencilFace {
    std::uint32_t fail{1};
    std::uint32_t depth_fail{1};
    std::uint32_t pass{1};
    std::uint32_t compare{8};
    bool operator==(const StencilFace&) const = default;
};

// Fixed pipeline state. Alpha test, fog and texture combining are compiled into the pixel program.
struct OutputState {
    bool depth_test{true};
    bool depth_write{true};
    std::uint32_t depth_compare{4}; // D3DCMPFUNC
    std::uint32_t cull{3};          // D3DCULL
    std::uint32_t fill{3};          // D3DFILLMODE
    bool blend{};
    std::uint32_t source_blend{2};
    std::uint32_t destination_blend{1};
    std::uint32_t blend_op{1};
    bool separate_alpha_blend{};
    std::uint32_t source_blend_alpha{2};
    std::uint32_t destination_blend_alpha{1};
    std::uint32_t blend_op_alpha{1};
    std::uint32_t color_write{0xf};
    bool stencil{};
    bool two_sided_stencil{};
    StencilFace front{}; // Clockwise faces, as in D3D9.
    StencilFace back{};
    std::uint32_t stencil_read_mask{0xffffffff};
    std::uint32_t stencil_write_mask{0xffffffff};
    std::uint32_t stencil_reference{};
    float depth_bias{};
    float slope_scale_depth_bias{};
    std::uint32_t blend_factor{0xffffffff}; // D3DCOLOR
    bool operator==(const OutputState&) const = default;
};

struct SamplerState {
    std::uint32_t address_u{1};
    std::uint32_t address_v{1};
    std::uint32_t address_w{1};
    std::uint32_t border_color{};
    std::uint32_t magnify{1};
    std::uint32_t minify{1};
    std::uint32_t mip{0};
    float lod_bias{};
    std::uint32_t max_mip_level{};
    std::uint32_t max_anisotropy{1};
    bool srgb{};
    bool operator==(const SamplerState&) const = default;
};

struct Viewport {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
    float min_z{0};
    float max_z{1};
    bool operator==(const Viewport&) const = default;
};

// Where a viewport goes in the target's own pixels, when the target is drawn at another size or place than the guest's.
struct Placement {
    float x{};
    float y{};
    float width{};
    float height{};
    bool operator==(const Placement&) const = default;
};

struct Targets {
    std::array<ImageView, render_targets> color{};
    ImageView depth{};
};

struct DrawCall {
    Targets targets;
    Viewport viewport;
    std::optional<Rect> scissor;
    bool reads_depth{}; // Not D3D9's: a texture may be a depth image, whose first component is the depth.
    std::optional<Placement> placement; // In place of the viewport's rectangle; scissor is then set and alone clips.
    OutputState output;
    std::uint32_t primitive{};       // D3DPRIMITIVETYPE, including fans.
    std::uint32_t vertex_count{};    // Vertices or, with indices, index count.
    std::int32_t base_vertex{};
    std::uint32_t first{};           // First vertex or index.
    std::span<const VertexElement> elements; // Only elements whose location the vertex program reads.
    std::array<VertexStream, vertex_streams> streams{};
    std::span<const std::byte> indices; // Empty for a nonindexed draw.
    bool indices_32{};
    std::uint64_t index_identity{};
    std::uint64_t index_revision{};
    ProgramRef vertex_program;
    ProgramRef pixel_program;
    std::span<const std::byte> vertex_constants; // Exactly vertex_program->constant_bytes.
    std::span<const std::byte> pixel_constants;
    std::array<std::shared_ptr<Image>, pixel_samplers> textures{}; // Null samples as opaque black.
    std::array<SamplerState, pixel_samplers> samplers{};
};

// The streams that a draw with these elements reads, a bit each. Its others are empty.
[[nodiscard]] constexpr std::uint32_t streams_of(std::span<const VertexElement> elements) noexcept {
    std::uint32_t streams = 0;
    for (const auto& element : elements) {
        streams |= element.stream < vertex_streams ? 1u << element.stream : 0u;
    }
    return streams;
}

// A box of texels. Block formats use block-aligned extents.
struct ImageRegion {
    std::uint32_t left{};
    std::uint32_t top{};
    std::uint32_t front{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t depth{1};
};

enum class CopyFilter : std::uint8_t { point, linear };

// Calls are serialized. Work may be batched, but read_image observes every earlier call, and the renderer
// copies any span it needs beyond the call. Errors leave the targets usable.
// Another number whenever the words of save_pipelines change.
inline constexpr std::uint32_t saved_pipelines_mark = 0x33504b51;

class Renderer {
public:
    virtual ~Renderer() = default;
    [[nodiscard]] virtual bool supports_image(const ImageDesc& description) const = 0;
    // Null reports an unavailable format or exhausted memory. New images read as zero.
    [[nodiscard]] virtual std::shared_ptr<Image> create_image(const ImageDesc& description) = 0;
    // Bytes use the D3D9 memory layout of the format. Rows are row_pitch apart and slices slice_pitch apart.
    virtual std::uint32_t write_image(const ImageView& destination, const ImageRegion& region,
                                      std::span<const std::byte> bytes, std::uint32_t row_pitch,
                                      std::uint32_t slice_pitch) = 0;
    virtual std::uint32_t read_image(const ImageView& source, std::span<std::byte> tight_bytes) = 0;
    // StretchRect semantics, including format conversion between color images.
    virtual std::uint32_t copy_image(const ImageView& source, const Rect& source_rect, const ImageView& destination,
                                     const Rect& destination_rect, CopyFilter filter) = 0;
    // flags are D3DCLEAR_*. Rects are already clipped to the viewport and targets; empty means nothing to clear.
    virtual std::uint32_t clear(const Targets& targets, std::span<const Rect> rects, std::uint32_t flags,
                                std::uint32_t argb, float z, std::uint32_t stencil) = 0;
    virtual std::uint32_t draw(const DrawCall& call) = 0;
    virtual void forget_buffer(std::uint64_t identity) noexcept = 0;
    virtual void flush() = 0;

    // What the graphics card has done, for event and occlusion queries. A point is everything called before it.
    // Without an implementation all work is done at once, and there are no occlusion counts.
    [[nodiscard]] virtual std::uint64_t mark() { return 0; }
    // Starts the work if it still waits to be sent.
    [[nodiscard]] virtual bool reached(std::uint64_t) { return true; }
    // Zero if the count is not available. The samples that pass between begin and end; queries may overlap.
    [[nodiscard]] virtual std::uint64_t begin_occlusion() { return 0; }
    virtual void end_occlusion(std::uint64_t) {}
    // Nullopt until the work is done.
    [[nodiscard]] virtual std::optional<std::uint64_t> occlusion(std::uint64_t) { return 0; }
    virtual void forget_occlusion(std::uint64_t) noexcept {}

    // The pipelines made so far, for a file, by their programs' identities. prepare_pipelines makes them again in the
    // background, before a draw asks for them; find gives the programs. What another graphics card made them with and
    // this one lacks is left out. First comes the mark, then each key's length and words.
    [[nodiscard]] virtual std::vector<std::byte> save_pipelines() const { return {}; }
    virtual void prepare_pipelines(std::span<const std::byte>, const std::function<ProgramRef(std::uint64_t)>&) {}
};

} // namespace pirates::d3d9
