#include "d3d9_methods.hpp"

#include "d3d9_method_list.hpp"

#include <span>

namespace pirates::d3d9 {
namespace {

enum class Returns { value, nothing, real };

// A method's slot is its place in the list.
template<std::size_t Count>
constexpr std::array<GuestMethod, Count> numbered(std::array<GuestMethod, Count> methods) noexcept {
    for (std::size_t slot = 0; slot < Count; ++slot) {
        methods[slot].slot = static_cast<std::uint32_t>(slot);
    }
    return methods;
}

#define PIRATES_METHOD(name, args, kind) \
    GuestMethod{#name, 0, args, Returns::kind != Returns::nothing, Returns::kind == Returns::real},
#define PIRATES_TABLE(type) numbered(std::array{PIRATES_##type##_METHODS(PIRATES_METHOD)})

constexpr std::array export_methods{GuestMethod{"Direct3DCreate9", 0, 1}};
constexpr auto factory_methods = PIRATES_TABLE(IDirect3D9);
constexpr auto device_methods = PIRATES_TABLE(IDirect3DDevice9);
constexpr auto surface_methods = PIRATES_TABLE(IDirect3DSurface9);
constexpr auto texture_methods = PIRATES_TABLE(IDirect3DTexture9);
constexpr auto vertex_buffer_methods = PIRATES_TABLE(IDirect3DVertexBuffer9);
constexpr auto vertex_declaration_methods = PIRATES_TABLE(IDirect3DVertexDeclaration9);
constexpr auto index_buffer_methods = PIRATES_TABLE(IDirect3DIndexBuffer9);
constexpr auto cube_texture_methods = PIRATES_TABLE(IDirect3DCubeTexture9);
constexpr auto volume_texture_methods = PIRATES_TABLE(IDirect3DVolumeTexture9);
constexpr auto volume_methods = PIRATES_TABLE(IDirect3DVolume9);
constexpr auto query_methods = PIRATES_TABLE(IDirect3DQuery9);
constexpr auto state_block_methods = PIRATES_TABLE(IDirect3DStateBlock9);
constexpr auto vertex_shader_methods = PIRATES_TABLE(IDirect3DVertexShader9);
constexpr auto pixel_shader_methods = PIRATES_TABLE(IDirect3DPixelShader9);
constexpr auto swap_chain_methods = PIRATES_TABLE(IDirect3DSwapChain9);
static_assert(device_methods.size() == 119 && factory_methods.size() == 17 && swap_chain_methods.size() == 10);

#undef PIRATES_TABLE
#undef PIRATES_METHOD

struct InterfaceTable {
    std::string_view name;
    std::span<const GuestMethod> methods;
};
constexpr std::array<InterfaceTable, guest_interfaces> tables{{
    {{}, export_methods},
    {"IDirect3D9", factory_methods},
    {"IDirect3DDevice9", device_methods},
    {"IDirect3DSurface9", surface_methods},
    {"IDirect3DTexture9", texture_methods},
    {"IDirect3DVertexBuffer9", vertex_buffer_methods},
    {"IDirect3DVertexDeclaration9", vertex_declaration_methods},
    {"IDirect3DIndexBuffer9", index_buffer_methods},
    {"IDirect3DCubeTexture9", cube_texture_methods},
    {"IDirect3DVolumeTexture9", volume_texture_methods},
    {"IDirect3DVolume9", volume_methods},
    {"IDirect3DQuery9", query_methods},
    {"IDirect3DStateBlock9", state_block_methods},
    {"IDirect3DVertexShader9", vertex_shader_methods},
    {"IDirect3DPixelShader9", pixel_shader_methods},
    {"IDirect3DSwapChain9", swap_chain_methods},
}};

} // namespace

std::string_view guest_interface_name(GuestInterface type) noexcept {
    return tables[static_cast<std::size_t>(type)].name;
}

std::uint32_t guest_slot_count(GuestInterface type) noexcept {
    return static_cast<std::uint32_t>(tables[static_cast<std::size_t>(type)].methods.size());
}

std::optional<GuestThunk> decode_guest_token(std::uint32_t address) noexcept {
    if (address < guest_token_base || (address - guest_token_base) % guest_slot_stride) {
        return std::nullopt;
    }
    const auto index = (address - guest_token_base) / guest_interface_stride;
    const auto slot = (address - guest_token_base) % guest_interface_stride / guest_slot_stride;
    if (index >= tables.size() || slot >= tables[index].methods.size()) {
        return std::nullopt;
    }
    return GuestThunk{static_cast<GuestInterface>(index), slot};
}

const GuestMethod& guest_method(GuestThunk thunk) noexcept {
    return tables[static_cast<std::size_t>(thunk.type)].methods[thunk.slot];
}

} // namespace pirates::d3d9
