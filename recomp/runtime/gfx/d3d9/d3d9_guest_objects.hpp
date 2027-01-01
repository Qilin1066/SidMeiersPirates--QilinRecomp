#pragma once

#include "d3d9_guest.hpp"
#include "d3d9_methods.hpp"
#include "d3d9_state.hpp"

#include <algorithm>
#include <deque>
#include <string>
#include <unordered_map>

// Host records behind the guest COM objects. Private to the d3d9_guest sources.
namespace pirates::d3d9 {

// First-fit allocator for lock bits and buffer contents.
class GuestArena {
public:
    GuestArena(std::uint32_t begin, std::uint32_t size);
    [[nodiscard]] std::optional<std::uint32_t> allocate(std::size_t size);
    void release(std::uint32_t address);
    void add(std::uint32_t begin, std::uint32_t size);
    [[nodiscard]] std::size_t allocations() const noexcept { return used_.size(); }

private:
    std::map<std::uint32_t, std::uint32_t> free_;
    std::unordered_map<std::uint32_t, std::uint32_t> used_;
};

struct Box {
    std::uint32_t left{};
    std::uint32_t top{};
    std::uint32_t right{};
    std::uint32_t bottom{};
    std::uint32_t front{};
    std::uint32_t back{1};
    bool operator==(const Box&) const = default;
};
[[nodiscard]] Box full_box(const LevelLayout& layout) noexcept;
[[nodiscard]] Box merge(const Box& left, const Box& right) noexcept;
// Expands a box of level zero to the texels it covers in a smaller level.
[[nodiscard]] Box scale_box(const Box& box, std::uint32_t level, const LevelLayout& layout,
    std::uint32_t block) noexcept;

// The bytes of a box inside a pitched level.
struct BoxBytes {
    std::size_t offset{};
    std::size_t row{};
    std::uint32_t rows{};
    std::uint32_t slices{};
};
[[nodiscard]] BoxBytes box_bytes(const Box& box, const LevelLayout& layout, const FormatInfo& format) noexcept;

struct MappedBits {
    std::uint32_t address{};
    std::size_t size{};
    Box box{};
    bool write{};
    bool mark_dirty{};
};

struct Level {
    LevelLayout layout{};
    std::vector<std::byte> bytes{}; // Lock layout. Empty reads as zero.
    bool host_current{true};        // False after the renderer wrote the image.
    std::optional<Box> dirty{};     // Not yet in the image or, in system memory, not yet copied by UpdateTexture.
    std::optional<MappedBits> mapped{};
};

// The pixels of one texture or standalone surface.
struct Storage {
    ImageDesc description{};
    FormatInfo format{};
    std::uint32_t usage{};
    std::uint32_t pool{};
    std::uint32_t levels{1};
    bool lockable{};
    std::vector<Level> contents{}; // Faces in order, each with its levels.
    std::shared_ptr<Image> image{};

    [[nodiscard]] std::uint32_t faces() const noexcept { return description.kind == ImageKind::cube ? 6u : 1u; }
    [[nodiscard]] Level& at(std::uint32_t face, std::uint32_t level) { return contents[face * levels + level]; }
    [[nodiscard]] ImageView view(std::uint32_t face, std::uint32_t level) const { return {image, level, face}; }
};

struct Object {
    explicit Object(GuestInterface kind) : type(kind) {}
    virtual ~Object() = default;
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    GuestInterface type;
    std::uint32_t address{};
    std::uint32_t refs{1};  // Guest references. The first one holds a device reference.
    std::uint32_t pins{};   // Bindings and ownership inside the device.
    std::uint32_t device{}; // Zero for a factory or device.
    std::uint32_t priority{};
    std::map<std::array<std::uint32_t, 4>, std::vector<std::byte>> private_data{};
};

struct Factory final : Object {
    Factory() : Object(GuestInterface::factory) {}
};

// A surface or volume. Texture levels share their texture's storage and reference count.
struct Surface final : Object {
    explicit Surface(GuestInterface kind) : Object(kind) {}
    std::uint32_t container{}; // The texture, or the swap chain of a backbuffer.
    bool texture_level{};
    std::uint32_t face{};
    std::uint32_t level{};
    Storage own{};
};

struct Texture final : Object {
    explicit Texture(GuestInterface kind) : Object(kind) {}
    Storage storage{};
    std::uint32_t lod{};
    std::uint32_t filter{2}; // D3DTEXF_LINEAR
    std::vector<std::uint32_t> children{};
};

// Contents live in the guest arena for the whole lifetime, so that locks and draws need no copy.
struct Buffer final : Object {
    explicit Buffer(GuestInterface kind) : Object(kind) {}
    std::uint32_t size{};
    std::uint32_t usage{};
    std::uint32_t pool{};
    std::uint32_t format{}; // FVF or index format.
    std::uint32_t bits{};
    std::uint32_t locks{};
    bool writing{};
    std::uint64_t identity{};
    std::uint64_t revision{1};
};

struct Declaration final : Object {
    Declaration() : Object(GuestInterface::vertex_declaration) {}
    std::vector<DeclarationElement> elements{};
    VertexLayout layout{};
};

struct Shader final : Object {
    explicit Shader(GuestInterface kind) : Object(kind) {}
    std::shared_ptr<const std::vector<std::uint32_t>> code{};
};

struct Query final : Object {
    Query() : Object(GuestInterface::query) {}
    std::uint32_t kind{};
    bool building{};
    std::uint64_t mark{};      // The renderer's point of the last Issue(END).
    std::uint64_t occlusion{}; // The renderer's count, zero if it has none.
    bool issued{};
};

struct SavedState final : Object {
    explicit SavedState(StateBlock value) : Object(GuestInterface::state_block), block(std::move(value)) {}
    StateBlock block;
    std::vector<std::uint32_t> held{};
};

struct PresentParameters { // D3DPRESENT_PARAMETERS on x86.
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
    std::uint32_t count{};
    std::uint32_t multisample{};
    std::uint32_t multisample_quality{};
    std::uint32_t swap_effect{};
    std::uint32_t window{};
    std::uint32_t windowed{};
    std::uint32_t automatic_depth{};
    std::uint32_t depth_format{};
    std::uint32_t flags{};
    std::uint32_t refresh{};
    std::uint32_t interval{};
};
static_assert(sizeof(PresentParameters) == 56);

struct SwapChain final : Object {
    SwapChain() : Object(GuestInterface::swap_chain) {}
    PresentParameters parameters{};
    std::vector<std::uint32_t> backbuffers{};
    std::shared_ptr<Image> front{};
};

using GammaRamp = std::array<std::uint16_t, 3 * 256>;

struct Recording {
    Registers values{};
    RegisterMask mask{};
    std::vector<std::uint32_t> held{};
};

struct Device final : Object {
    Device() : Object(GuestInterface::device) {}
    std::uint32_t factory{};
    std::array<std::uint32_t, 4> creation{}; // D3DDEVICE_CREATION_PARAMETERS
    std::uint32_t chain{};
    std::uint32_t automatic_depth{};
    std::array<std::uint32_t, render_targets> targets{};
    std::uint32_t depth{};
    Registers registers{};
    std::unique_ptr<Recording> recording{};
    bool inside_scene{};
    bool lost{};
    bool cursor_visible{};
    bool software_vertices{};
    std::array<std::uint32_t, 2> clip_status{0, 0xffffffff};
    std::map<std::uint32_t, std::array<std::byte, 1024>> palettes{};
    std::uint32_t palette{};
    std::unique_ptr<GammaRamp> gamma{};
    bool gamma_changed{};
    std::unique_ptr<CursorPicture> cursor{};
    std::uint32_t patch_segments{}; // A float's bits.
    std::uint32_t scanline{};
    std::unordered_map<std::uint32_t, std::uint32_t> fvf_declarations{};

    // Derived draw state, rebuilt only after a change.
    bool targets_changed{true};
    bool textures_changed{true};
    bool output_changed{true};
    bool programs_changed{true};
    bool constants_changed{};        // What only constants hold. Unused while programs_changed is set.
    bool pixel_constants_changed{};
    std::uint32_t primitive{}; // Of the last draw.
    bool lights_changed{true};
    bool layout_changed{true};
    bool elements_changed{true};
    std::uint64_t texture_epoch{};
    const VertexLayout* layout{};
    std::vector<Light> lights{};
    std::array<std::shared_ptr<Image>, pixel_samplers> textures{};
    std::array<SamplerState, pixel_samplers> samplers{};
    ProgramPair programs{};
    std::vector<VertexElement> elements{};
    std::uint32_t streams_read{};
    DrawCall call{};
    std::uint32_t streams_set{}; // Of the call, a bit each.

    void invalidate() noexcept {
        targets_changed = textures_changed = output_changed = programs_changed = true;
        lights_changed = layout_changed = elements_changed = true;
    }
};

// Converts presentable pixels to BGRA. False names an unsupported format to the caller.
[[nodiscard]] bool convert_to_bgra(std::uint32_t format, std::span<const std::byte> pixels, std::span<std::byte> bgra);
// Encodes a D3DCOLOR as one texel. Returns zero bytes for an unsupported format.
struct Texel {
    std::array<std::byte, 16> bytes{};
    std::size_t size{};
};
[[nodiscard]] Texel encode_texel(std::uint32_t format, std::uint32_t argb) noexcept;

} // namespace pirates::d3d9
