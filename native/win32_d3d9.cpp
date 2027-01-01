#include "win32_d3d9.hpp"
#include "d3d9_methods.hpp"
#include "x86_abi.hpp"

#define CINTERFACE
#include <d3d9.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace pirates {
namespace {

using Args = std::span<const std::uint32_t>;
using x86_abi::read32;
using x86_abi::write32;

constexpr std::string_view module = "d3d9.dll";
constexpr std::uint32_t token_base = 0xf2800000;
constexpr std::uint32_t interface_stride = 0x1000;
constexpr std::uint32_t slot_stride = 16;
constexpr std::uint32_t invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
constexpr std::uint32_t bad_pointer = static_cast<std::uint32_t>(E_POINTER);
enum class Interface : std::uint32_t { exports, factory, device, surface, texture, vertex_buffer, vertex_declaration };
constexpr std::array interface_names{std::string_view{}, std::string_view{"IDirect3D9"},
                                     std::string_view{"IDirect3DDevice9"}, std::string_view{"IDirect3DSurface9"},
                                     std::string_view{"IDirect3DTexture9"}, std::string_view{"IDirect3DVertexBuffer9"},
                                     std::string_view{"IDirect3DVertexDeclaration9"}};
constexpr std::array slot_counts{
    std::size_t{1}, sizeof(IDirect3D9Vtbl) / sizeof(void*), sizeof(IDirect3DDevice9Vtbl) / sizeof(void*),
    sizeof(IDirect3DSurface9Vtbl) / sizeof(void*), sizeof(IDirect3DTexture9Vtbl) / sizeof(void*),
    sizeof(IDirect3DVertexBuffer9Vtbl) / sizeof(void*), sizeof(IDirect3DVertexDeclaration9Vtbl) / sizeof(void*),
};
static_assert(slot_counts[1] == 17 && slot_counts[2] == 119 && slot_counts[3] == 17 && slot_counts[4] == 22 &&
              slot_counts[5] == 14 && slot_counts[6] == 5);
constexpr auto dual_backbuffer_arena_overhead =
    (slot_counts[1] + slot_counts[2] + 3 * slot_counts[3] + 5) * sizeof(std::uint32_t);
static_assert(sizeof(D3DCAPS9) == 304 && offsetof(D3DCAPS9, DeviceType) == 0 && offsetof(D3DCAPS9, AdapterOrdinal) == 4);
// The x64 SDK structure has trailing padding that is absent from the guest record.
constexpr auto guest_adapter_identifier_size = offsetof(D3DADAPTER_IDENTIFIER9, WHQLLevel) + sizeof(DWORD);
static_assert(guest_adapter_identifier_size == 1100 && offsetof(D3DADAPTER_IDENTIFIER9, Description) == 512 &&
              offsetof(D3DADAPTER_IDENTIFIER9, VendorId) == 1064 && offsetof(D3DADAPTER_IDENTIFIER9, DeviceId) == 1068);
static_assert(sizeof(D3DDISPLAYMODE) == 16 && offsetof(D3DDISPLAYMODE, Format) == 12);

constexpr std::uint32_t token(Interface type, std::uint32_t slot) noexcept {
    return token_base + static_cast<std::uint32_t>(type) * interface_stride + slot * slot_stride;
}

static_assert(token_base == d3d9::guest_token_base &&
              token(Interface::vertex_declaration, 4) ==
                  d3d9::guest_token(d3d9::GuestInterface::vertex_declaration, 4));

constexpr std::array imports_table{
    Pe32ImportThunk{module, std::string_view{"Direct3DCreate9"}, token(Interface::exports, 0)},
};
constexpr std::array thunk_pages_table{
    token(Interface::exports, 0), token(Interface::factory, 0),
    token(Interface::device, 0), token(Interface::surface, 0), token(Interface::texture, 0),
    token(Interface::vertex_buffer, 0), token(Interface::vertex_declaration, 0),
};

constexpr auto full_thunk_pages_table = [] {
    std::array<std::uint32_t, d3d9::guest_interfaces> pages{};
    for (std::size_t index = 0; index < pages.size(); ++index) {
        pages[index] = d3d9::guest_token(static_cast<d3d9::GuestInterface>(index), 0);
    }
    return pages;
}();

// Slots are offsets in the SDK vtable. The guest stores four-byte thunk tokens.
constexpr auto adapter_count = offsetof(IDirect3D9Vtbl, GetAdapterCount) / sizeof(void*);
constexpr auto adapter_identifier = offsetof(IDirect3D9Vtbl, GetAdapterIdentifier) / sizeof(void*);
constexpr auto adapter_mode_count = offsetof(IDirect3D9Vtbl, GetAdapterModeCount) / sizeof(void*);
constexpr auto enum_adapter_modes = offsetof(IDirect3D9Vtbl, EnumAdapterModes) / sizeof(void*);
constexpr auto adapter_display_mode = offsetof(IDirect3D9Vtbl, GetAdapterDisplayMode) / sizeof(void*);
constexpr auto check_device_type = offsetof(IDirect3D9Vtbl, CheckDeviceType) / sizeof(void*);
constexpr auto check_device_format = offsetof(IDirect3D9Vtbl, CheckDeviceFormat) / sizeof(void*);
constexpr auto check_device_multisample = offsetof(IDirect3D9Vtbl, CheckDeviceMultiSampleType) / sizeof(void*);
constexpr auto check_depth_stencil_match = offsetof(IDirect3D9Vtbl, CheckDepthStencilMatch) / sizeof(void*);
constexpr auto factory_caps = offsetof(IDirect3D9Vtbl, GetDeviceCaps) / sizeof(void*);
constexpr auto create_device = offsetof(IDirect3D9Vtbl, CreateDevice) / sizeof(void*);
constexpr auto test_cooperative_level = offsetof(IDirect3DDevice9Vtbl, TestCooperativeLevel) / sizeof(void*);
constexpr auto get_factory = offsetof(IDirect3DDevice9Vtbl, GetDirect3D) / sizeof(void*);
constexpr auto device_caps = offsetof(IDirect3DDevice9Vtbl, GetDeviceCaps) / sizeof(void*);
constexpr auto create_texture_slot = offsetof(IDirect3DDevice9Vtbl, CreateTexture) / sizeof(void*);
constexpr auto get_texture_slot = offsetof(IDirect3DDevice9Vtbl, GetTexture) / sizeof(void*);
constexpr auto set_texture_slot = offsetof(IDirect3DDevice9Vtbl, SetTexture) / sizeof(void*);
constexpr auto set_texture_stage_state_slot = offsetof(IDirect3DDevice9Vtbl, SetTextureStageState) / sizeof(void*);
constexpr auto set_sampler_state_slot = offsetof(IDirect3DDevice9Vtbl, SetSamplerState) / sizeof(void*);
constexpr auto get_texture_stage_state_slot = offsetof(IDirect3DDevice9Vtbl, GetTextureStageState) / sizeof(void*);
constexpr auto get_sampler_state_slot = offsetof(IDirect3DDevice9Vtbl, GetSamplerState) / sizeof(void*);
constexpr auto texture_get_level_count = offsetof(IDirect3DTexture9Vtbl, GetLevelCount) / sizeof(void*);
constexpr auto texture_get_level_desc = offsetof(IDirect3DTexture9Vtbl, GetLevelDesc) / sizeof(void*);
constexpr auto texture_get_surface_level = offsetof(IDirect3DTexture9Vtbl, GetSurfaceLevel) / sizeof(void*);
constexpr auto texture_lock_rect = offsetof(IDirect3DTexture9Vtbl, LockRect) / sizeof(void*);
constexpr auto texture_unlock_rect = offsetof(IDirect3DTexture9Vtbl, UnlockRect) / sizeof(void*);
constexpr auto create_target = offsetof(IDirect3DDevice9Vtbl, CreateRenderTarget) / sizeof(void*);
constexpr auto create_depth = offsetof(IDirect3DDevice9Vtbl, CreateDepthStencilSurface) / sizeof(void*);
constexpr auto present_frame = offsetof(IDirect3DDevice9Vtbl, Present) / sizeof(void*);
constexpr auto get_back_buffer = offsetof(IDirect3DDevice9Vtbl, GetBackBuffer) / sizeof(void*);
constexpr auto set_gamma_ramp = offsetof(IDirect3DDevice9Vtbl, SetGammaRamp) / sizeof(void*);
constexpr auto get_gamma_ramp = offsetof(IDirect3DDevice9Vtbl, GetGammaRamp) / sizeof(void*);
constexpr auto get_target = offsetof(IDirect3DDevice9Vtbl, GetRenderTarget) / sizeof(void*);
constexpr auto get_depth = offsetof(IDirect3DDevice9Vtbl, GetDepthStencilSurface) / sizeof(void*);
constexpr auto stretch = offsetof(IDirect3DDevice9Vtbl, StretchRect) / sizeof(void*);
constexpr auto begin_scene = offsetof(IDirect3DDevice9Vtbl, BeginScene) / sizeof(void*);
constexpr auto end_scene = offsetof(IDirect3DDevice9Vtbl, EndScene) / sizeof(void*);
constexpr auto set_transform = offsetof(IDirect3DDevice9Vtbl, SetTransform) / sizeof(void*);
constexpr auto get_transform = offsetof(IDirect3DDevice9Vtbl, GetTransform) / sizeof(void*);
constexpr auto set_viewport = offsetof(IDirect3DDevice9Vtbl, SetViewport) / sizeof(void*);
constexpr auto get_viewport = offsetof(IDirect3DDevice9Vtbl, GetViewport) / sizeof(void*);
constexpr auto set_indices = offsetof(IDirect3DDevice9Vtbl, SetIndices) / sizeof(void*);
constexpr auto get_indices = offsetof(IDirect3DDevice9Vtbl, GetIndices) / sizeof(void*);
constexpr auto set_fvf = offsetof(IDirect3DDevice9Vtbl, SetFVF) / sizeof(void*);
constexpr auto set_render_state = offsetof(IDirect3DDevice9Vtbl, SetRenderState) / sizeof(void*);
constexpr auto get_render_state = offsetof(IDirect3DDevice9Vtbl, GetRenderState) / sizeof(void*);
constexpr auto create_vertex_buffer = offsetof(IDirect3DDevice9Vtbl, CreateVertexBuffer) / sizeof(void*);
constexpr auto set_stream_source = offsetof(IDirect3DDevice9Vtbl, SetStreamSource) / sizeof(void*);
constexpr auto get_stream_source = offsetof(IDirect3DDevice9Vtbl, GetStreamSource) / sizeof(void*);
constexpr auto draw_primitive = offsetof(IDirect3DDevice9Vtbl, DrawPrimitive) / sizeof(void*);
constexpr auto draw_primitive_up = offsetof(IDirect3DDevice9Vtbl, DrawPrimitiveUP) / sizeof(void*);
constexpr auto set_render_target = offsetof(IDirect3DDevice9Vtbl, SetRenderTarget) / sizeof(void*);
constexpr auto set_depth_stencil = offsetof(IDirect3DDevice9Vtbl, SetDepthStencilSurface) / sizeof(void*);
constexpr auto clear_attachments = offsetof(IDirect3DDevice9Vtbl, Clear) / sizeof(void*);
constexpr std::uint32_t xyzrhw_diffuse_fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
constexpr std::uint32_t xyzrhw_diffuse_stride = 20;
constexpr std::uint32_t xyzrhw_diffuse_tex1_fvf = xyzrhw_diffuse_fvf | D3DFVF_TEX1;
constexpr std::uint32_t xyzrhw_diffuse_tex1_stride = 28;
constexpr std::uint32_t xyzrhw_diffuse_tex2_fvf = xyzrhw_diffuse_fvf | D3DFVF_TEX2;
constexpr std::uint32_t xyzrhw_diffuse_tex2_stride = 36;
constexpr std::uint32_t vertex_size_for_fvf(std::uint32_t fvf) noexcept {
    switch (fvf) {
    case xyzrhw_diffuse_tex2_fvf: return xyzrhw_diffuse_tex2_stride;
    case xyzrhw_diffuse_tex1_fvf: return xyzrhw_diffuse_tex1_stride;
    default: return xyzrhw_diffuse_stride;
    }
}
constexpr std::size_t max_managed_texture_bytes = 128u * 1024u * 1024u;
constexpr std::size_t max_vertex_buffer_bytes = 64u * 1024u * 1024u;
constexpr std::uint32_t max_draw_triangles = 4096;
using MatrixWords = std::array<std::uint32_t, 16>;
constexpr MatrixWords identity_matrix{
    0x3f800000, 0, 0, 0, 0, 0x3f800000, 0, 0, 0, 0, 0x3f800000, 0, 0, 0, 0, 0x3f800000,
};
constexpr std::array<std::uint32_t, 5> stored_transforms{
    D3DTS_VIEW, D3DTS_PROJECTION, D3DTS_TEXTURE0, D3DTS_TEXTURE1, D3DTS_WORLD,
};
using DeviceTransforms = std::array<MatrixWords, stored_transforms.size()>;
constexpr auto get_device = offsetof(IDirect3DSurface9Vtbl, GetDevice) / sizeof(void*);
constexpr auto get_type = offsetof(IDirect3DSurface9Vtbl, GetType) / sizeof(void*);
constexpr auto get_container = offsetof(IDirect3DSurface9Vtbl, GetContainer) / sizeof(void*);
constexpr auto get_desc = offsetof(IDirect3DSurface9Vtbl, GetDesc) / sizeof(void*);
constexpr auto lock_rect = offsetof(IDirect3DSurface9Vtbl, LockRect) / sizeof(void*);
constexpr auto unlock_rect = offsetof(IDirect3DSurface9Vtbl, UnlockRect) / sizeof(void*);
constexpr auto vertex_buffer_lock = offsetof(IDirect3DVertexBuffer9Vtbl, Lock) / sizeof(void*);
constexpr auto vertex_buffer_unlock = offsetof(IDirect3DVertexBuffer9Vtbl, Unlock) / sizeof(void*);
constexpr auto vertex_buffer_description = offsetof(IDirect3DVertexBuffer9Vtbl, GetDesc) / sizeof(void*);
constexpr auto declaration_get = offsetof(IDirect3DVertexDeclaration9Vtbl, GetDeclaration) / sizeof(void*);
#define PIRATES_DEVICE_SLOT(name) (offsetof(IDirect3DDevice9Vtbl, name) / sizeof(void*))
constexpr auto create_declaration = PIRATES_DEVICE_SLOT(CreateVertexDeclaration);
constexpr auto set_declaration = PIRATES_DEVICE_SLOT(SetVertexDeclaration);
constexpr auto get_declaration = PIRATES_DEVICE_SLOT(GetVertexDeclaration);
constexpr auto get_fvf = PIRATES_DEVICE_SLOT(GetFVF);
constexpr auto evict_managed = PIRATES_DEVICE_SLOT(EvictManagedResources);
constexpr auto create_vertex_shader = PIRATES_DEVICE_SLOT(CreateVertexShader);
constexpr auto set_vertex_shader = PIRATES_DEVICE_SLOT(SetVertexShader);
constexpr auto get_vertex_shader = PIRATES_DEVICE_SLOT(GetVertexShader);
constexpr auto create_pixel_shader = PIRATES_DEVICE_SLOT(CreatePixelShader);
constexpr auto set_pixel_shader = PIRATES_DEVICE_SLOT(SetPixelShader);
constexpr auto get_pixel_shader = PIRATES_DEVICE_SLOT(GetPixelShader);
#undef PIRATES_DEVICE_SLOT
static_assert(offsetof(IDirect3DVertexDeclaration9Vtbl, GetDevice) / sizeof(void*) == get_device && declaration_get == 4);
static_assert(create_declaration == 86 && create_vertex_shader == 91 && create_pixel_shader == 106);
static_assert(sizeof(D3DVERTEXELEMENT9) == 8 && offsetof(D3DVERTEXELEMENT9, Usage) == 6);
constexpr std::size_t guest_locked_rect_size = 2 * sizeof(std::uint32_t);
static_assert(get_container == 11 && lock_rect == 13 && unlock_rect == 14);
static_assert(create_texture_slot == 23 && get_texture_slot == 64 && set_texture_slot == 65 &&
              set_texture_stage_state_slot == 67 && set_sampler_state_slot == 69);
static_assert(get_texture_stage_state_slot == 66 && get_sampler_state_slot == 68);
static_assert(texture_get_level_count == 13 && texture_get_level_desc == 17 && texture_get_surface_level == 18 &&
              texture_lock_rect == 19 && texture_unlock_rect == 20);
static_assert(offsetof(IDirect3DTexture9Vtbl, GetDevice) / sizeof(void*) == get_device &&
              offsetof(IDirect3DTexture9Vtbl, GetType) / sizeof(void*) == get_type);
static_assert(offsetof(IDirect3DVertexBuffer9Vtbl, GetDevice) / sizeof(void*) == get_device &&
              offsetof(IDirect3DVertexBuffer9Vtbl, GetType) / sizeof(void*) == get_type);
static_assert(create_vertex_buffer == 26 && draw_primitive == 81 && set_stream_source == 100 && get_stream_source == 101);
static_assert(vertex_buffer_lock == 11 && vertex_buffer_unlock == 12 && vertex_buffer_description == 13);
static_assert(sizeof(D3DVERTEXBUFFER_DESC) == 24);
static_assert(set_indices == 104 && get_indices == 105);
static_assert(test_cooperative_level == 3);
static_assert(set_gamma_ramp == 21 && get_gamma_ramp == 22 && sizeof(D3DGAMMARAMP) == 1536 &&
              offsetof(D3DGAMMARAMP, green) == 512 && offsetof(D3DGAMMARAMP, blue) == 1024);
static_assert(set_transform == 44 && get_transform == 45 && sizeof(D3DMATRIX) == sizeof(MatrixWords));
static_assert(set_viewport == 47 && get_viewport == 48 && sizeof(D3DVIEWPORT9) == 24);
static_assert(set_fvf == 89 && set_render_state == 57 && get_render_state == 58 && draw_primitive_up == 83);
static_assert(set_render_target == 37 && set_depth_stencil == 39 && clear_attachments == 43);

struct Method {
    std::uint32_t slot;
    std::uint8_t args;
    std::string_view name;
    bool returns_value{true};
};

constexpr std::array common_methods{Method{0, 3, "QueryInterface"}, Method{1, 1, "AddRef"}, Method{2, 1, "Release"}};
constexpr std::array factory_methods{Method{adapter_count, 1, "GetAdapterCount"},
                                     Method{adapter_identifier, 4, "GetAdapterIdentifier"},
                                     Method{adapter_mode_count, 3, "GetAdapterModeCount"},
                                     Method{enum_adapter_modes, 5, "EnumAdapterModes"},
                                     Method{adapter_display_mode, 3, "GetAdapterDisplayMode"},
                                     Method{check_device_type, 6, "CheckDeviceType"},
                                     Method{check_device_format, 7, "CheckDeviceFormat"},
                                     Method{check_device_multisample, 7, "CheckDeviceMultiSampleType"},
                                     Method{check_depth_stencil_match, 6, "CheckDepthStencilMatch"},
                                     Method{factory_caps, 4, "GetDeviceCaps"},
                                     Method{create_device, 7, "CreateDevice"}};
constexpr std::array device_methods{
    Method{test_cooperative_level, 1, "TestCooperativeLevel"},
    Method{evict_managed, 1, "EvictManagedResources"},
    Method{get_factory, 2, "GetDirect3D"}, Method{device_caps, 2, "GetDeviceCaps"},
    Method{create_target, 9, "CreateRenderTarget"},
    Method{create_depth, 9, "CreateDepthStencilSurface"}, Method{stretch, 6, "StretchRect"},
    Method{get_back_buffer, 5, "GetBackBuffer"}, Method{get_target, 3, "GetRenderTarget"},
    Method{set_gamma_ramp, 4, "SetGammaRamp", false}, Method{get_gamma_ramp, 3, "GetGammaRamp", false},
    Method{get_depth, 2, "GetDepthStencilSurface"},
    Method{begin_scene, 1, "BeginScene"}, Method{end_scene, 1, "EndScene"},
    Method{set_transform, 3, "SetTransform"}, Method{get_transform, 3, "GetTransform"},
    Method{set_viewport, 2, "SetViewport"}, Method{get_viewport, 2, "GetViewport"},
    Method{set_indices, 2, "SetIndices"}, Method{get_indices, 2, "GetIndices"},
    Method{create_declaration, 3, "CreateVertexDeclaration"}, Method{set_declaration, 2, "SetVertexDeclaration"},
    Method{get_declaration, 2, "GetVertexDeclaration"}, Method{get_fvf, 2, "GetFVF"},
    Method{create_vertex_shader, 3, "CreateVertexShader"}, Method{set_vertex_shader, 2, "SetVertexShader"},
    Method{get_vertex_shader, 2, "GetVertexShader"}, Method{create_pixel_shader, 3, "CreatePixelShader"},
    Method{set_pixel_shader, 2, "SetPixelShader"}, Method{get_pixel_shader, 2, "GetPixelShader"},
};
constexpr std::array declaration_methods{Method{get_device, 2, "GetDevice"},
                                         Method{declaration_get, 3, "GetDeclaration"}};
constexpr std::array surface_methods{Method{get_device, 2, "GetDevice"}, Method{get_type, 1, "GetType"},
                                     Method{get_desc, 2, "GetDesc"}, Method{lock_rect, 4, "LockRect"},
                                     Method{unlock_rect, 1, "UnlockRect"}};
constexpr Method container_method{get_container, 3, "GetContainer"};
constexpr std::array texture_device_methods{
    Method{create_texture_slot, 9, "CreateTexture"}, Method{get_texture_slot, 3, "GetTexture"},
    Method{set_texture_slot, 3, "SetTexture"}, Method{set_texture_stage_state_slot, 4, "SetTextureStageState"},
    Method{set_sampler_state_slot, 4, "SetSamplerState"},
};
constexpr std::array texture_register_getters{
    Method{get_texture_stage_state_slot, 4, "GetTextureStageState"},
    Method{get_sampler_state_slot, 4, "GetSamplerState"},
};
constexpr std::array texture_methods{
    Method{get_device, 2, "GetDevice"}, Method{get_type, 1, "GetType"},
    Method{texture_get_level_count, 1, "GetLevelCount"}, Method{texture_get_level_desc, 3, "GetLevelDesc"},
    Method{texture_get_surface_level, 3, "GetSurfaceLevel"},
    Method{texture_lock_rect, 5, "LockRect"}, Method{texture_unlock_rect, 2, "UnlockRect"},
};
constexpr Method create_factory{0, 1, "Direct3DCreate9"};
constexpr Method present_method{present_frame, 5, "Present"};
constexpr std::array draw_methods{Method{set_fvf, 2, "SetFVF"}, Method{set_render_state, 3, "SetRenderState"},
                                  Method{get_render_state, 3, "GetRenderState"},
                                  Method{draw_primitive_up, 5, "DrawPrimitiveUP"},
                                  Method{draw_primitive, 4, "DrawPrimitive"},
                                  Method{create_vertex_buffer, 7, "CreateVertexBuffer"},
                                  Method{set_stream_source, 5, "SetStreamSource"},
                                  Method{get_stream_source, 5, "GetStreamSource"}};
constexpr std::array vertex_buffer_methods{
    Method{get_device, 2, "GetDevice"}, Method{get_type, 1, "GetType"},
    Method{vertex_buffer_lock, 5, "Lock"}, Method{vertex_buffer_unlock, 1, "Unlock"},
    Method{vertex_buffer_description, 2, "GetDesc"},
};
constexpr std::array explicit_clear_methods{
    Method{set_render_target, 3, "SetRenderTarget"}, Method{set_depth_stencil, 2, "SetDepthStencilSurface"},
    Method{clear_attachments, 7, "Clear"},
};
constexpr std::array<std::uint32_t, 3> explicit_clear_depth_formats{D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D24X8};

struct Thunk {
    Interface type;
    std::uint32_t slot;
};

std::optional<Thunk> decode(std::uint32_t address) noexcept {
    if (address < token_base || (address - token_base) % slot_stride) {
        return std::nullopt;
    }
    const auto index = (address - token_base) / interface_stride;
    const auto slot = (address - token_base) % interface_stride / slot_stride;
    if (index >= slot_counts.size() || slot >= slot_counts[index]) {
        return std::nullopt;
    }
    return Thunk{static_cast<Interface>(index), slot};
}

const Method* method(Thunk thunk, bool presents = false, bool draws = false, bool explicit_clears = false,
                     std::uint32_t texture_stages = 0) noexcept {
    if (thunk.type == Interface::exports) {
        return &create_factory;
    }
    if ((thunk.type == Interface::texture && !texture_stages) || (thunk.type == Interface::vertex_buffer && !draws)) {
        return nullptr;
    }
    if (thunk.slot < common_methods.size()) {
        return &common_methods[thunk.slot];
    }
    if (presents && thunk.type == Interface::device && thunk.slot == present_frame) {
        return &present_method;
    }
    if (draws && thunk.type == Interface::device) {
        const auto found = std::ranges::find(draw_methods, thunk.slot, &Method::slot);
        if (found != draw_methods.end()) {
            return &*found;
        }
    }
    if (explicit_clears && thunk.type == Interface::device) {
        const auto found = std::ranges::find(explicit_clear_methods, thunk.slot, &Method::slot);
        if (found != explicit_clear_methods.end()) {
            return &*found;
        }
    }
    if (texture_stages && thunk.type == Interface::device) {
        const auto found = std::ranges::find(texture_device_methods, thunk.slot, &Method::slot);
        if (found != texture_device_methods.end()) {
            return &*found;
        }
        if (texture_stages == 2) {
            const auto getter = std::ranges::find(texture_register_getters, thunk.slot, &Method::slot);
            if (getter != texture_register_getters.end()) {
                return &*getter;
            }
        }
    }
    if (texture_stages && thunk.type == Interface::surface && thunk.slot == get_container) {
        return &container_method;
    }
    std::span<const Method> methods = factory_methods;
    if (thunk.type == Interface::device) {
        methods = device_methods;
    } else if (thunk.type == Interface::surface) {
        methods = surface_methods;
    } else if (thunk.type == Interface::texture) {
        methods = texture_methods;
    } else if (thunk.type == Interface::vertex_buffer) {
        methods = vertex_buffer_methods;
    } else if (thunk.type == Interface::vertex_declaration) {
        methods = declaration_methods;
    }
    const auto found = std::ranges::find(methods, thunk.slot, &Method::slot);
    return found == methods.end() ? nullptr : &*found;
}

bool supports_iid(Interface type, const GUID& iid) noexcept {
    return iid == IID_IUnknown || (type == Interface::factory && iid == IID_IDirect3D9) ||
           (type == Interface::device && iid == IID_IDirect3DDevice9) ||
           (type == Interface::surface && (iid == IID_IDirect3DSurface9 || iid == IID_IDirect3DResource9)) ||
           (type == Interface::texture &&
               (iid == IID_IDirect3DTexture9 || iid == IID_IDirect3DBaseTexture9 || iid == IID_IDirect3DResource9)) ||
           (type == Interface::vertex_buffer && (iid == IID_IDirect3DVertexBuffer9 || iid == IID_IDirect3DResource9)) ||
           (type == Interface::vertex_declaration && iid == IID_IDirect3DVertexDeclaration9);
}

bool packed_color_format(std::uint32_t format) noexcept {
    return format == D3DFMT_R5G6B5 || format == D3DFMT_X1R5G5B5;
}

bool standalone_copy_format(std::uint32_t format) noexcept {
    return packed_color_format(format) || format == D3DFMT_A8;
}

bool supports_format(std::uint32_t format, bool depth) noexcept {
    return depth ? (format == D3DFMT_D16 || format == D3DFMT_D24S8 || format == D3DFMT_D24X8 || format == D3DFMT_D32)
                 : (format == D3DFMT_A8R8G8B8 || format == D3DFMT_X8R8G8B8 || standalone_copy_format(format));
}

bool supports_windowed_pair(std::uint32_t color, std::uint32_t depth) noexcept {
    return (color == D3DFMT_A8R8G8B8 || color == D3DFMT_X8R8G8B8 || packed_color_format(color)) &&
           (depth == D3DFMT_D16 || depth == D3DFMT_D24S8 || depth == D3DFMT_D24X8);
}

Win32D3d9DrawBackend* optional_draw_backend(Win32D3d9Backend* backend) {
    auto* draw = dynamic_cast<Win32D3d9DrawBackend*>(backend);
    return draw && (backend->supports_attachment_pair(D3DFMT_A8R8G8B8, D3DFMT_D24S8) ||
                    backend->supports_attachment_pair(D3DFMT_X8R8G8B8, D3DFMT_D24S8)) ? draw : nullptr;
}

Win32D3d9ExplicitClearBackend* optional_explicit_clear_backend(Win32D3d9Backend* backend) {
    auto* clear = dynamic_cast<Win32D3d9ExplicitClearBackend*>(backend);
    return clear && std::ranges::any_of(explicit_clear_depth_formats, [clear](std::uint32_t format) {
        return clear->supports_explicit_alpha_depth_clear(format);
    }) ? clear : nullptr;
}

Win32D3d9TextureBackend* optional_texture_backend(Win32D3d9Backend* backend) {
    auto* textures = dynamic_cast<Win32D3d9TextureBackend*>(backend);
    return textures && textures->supports_stage0_texture() ? textures : nullptr;
}

Win32D3d9DualTextureBackend* optional_dual_texture_backend(Win32D3d9Backend* backend) {
    auto* textures = dynamic_cast<Win32D3d9DualTextureBackend*>(backend);
    return textures && backend->supports_attachment_pair(D3DFMT_A8R8G8B8, D3DFMT_D24S8) &&
           backend->supports_attachment_pair(D3DFMT_X8R8G8B8, D3DFMT_D24S8) && textures->supports_dual_texture()
        ? textures : nullptr;
}

std::optional<Win32D3d9Rect> read_rect(const X86Memory& memory, std::uint32_t address) {
    if (!address) {
        return std::nullopt;
    }
    const auto bytes = memory.read(address, sizeof(std::uint32_t) * 4);
    return Win32D3d9Rect{std::bit_cast<std::int32_t>(read32(bytes)), std::bit_cast<std::int32_t>(read32(bytes, 4)),
                         std::bit_cast<std::int32_t>(read32(bytes, 8)), std::bit_cast<std::int32_t>(read32(bytes, 12))};
}

Win32D3d9Rect full_rect(const Win32D3d9SurfaceDesc& desc) noexcept {
    return {0, 0, static_cast<std::int32_t>(desc.width), static_cast<std::int32_t>(desc.height)};
}

bool inside(const Win32D3d9Rect& rect, const Win32D3d9Rect& full) noexcept {
    return rect.left >= 0 && rect.top >= 0 && rect.left < rect.right && rect.top < rect.bottom &&
           rect.right <= full.right && rect.bottom <= full.bottom;
}

struct StageOperation {
    std::uint32_t operation{};
    bool texture_arg1{};
    bool configured_arg2{};

    [[nodiscard]] std::optional<Win32D3d9TextureOp> selected(bool has_previous) const noexcept {
        if (texture_arg1 && operation == D3DTOP_SELECTARG1) {
            return Win32D3d9TextureOp::select_texture;
        }
        if (texture_arg1 && configured_arg2 && operation == D3DTOP_MODULATE) {
            return has_previous ? Win32D3d9TextureOp::modulate_texture_current
                                : Win32D3d9TextureOp::modulate_texture_diffuse;
        }
        return std::nullopt;
    }
};

struct TextureStage {
    std::uint32_t texture{};
    StageOperation color{};
    StageOperation alpha{};
    std::uint32_t address_u{D3DTADDRESS_WRAP};
    std::uint32_t address_v{D3DTADDRESS_WRAP};
    std::uint32_t coordinate{};
    std::uint32_t displacement_map_offset{};

    [[nodiscard]] bool disabled() const noexcept {
        return color.operation == D3DTOP_DISABLE && alpha.operation == D3DTOP_DISABLE;
    }
    [[nodiscard]] std::optional<Win32D3d9TextureCombiner> point_combiner(bool has_previous) const noexcept {
        const auto color_op = color.selected(has_previous);
        const auto alpha_op = alpha.selected(has_previous);
        if (!color_op || !alpha_op || address_u != D3DTADDRESS_CLAMP || address_v != D3DTADDRESS_CLAMP) {
            return std::nullopt;
        }
        return Win32D3d9TextureCombiner{*color_op, *alpha_op};
    }
};

// These stage settings correspond to the fixed-function point/clamp profile.
constexpr std::optional<std::uint32_t> texture_stage_register(std::uint32_t selector) noexcept {
    switch (selector) {
    case D3DTSS_BUMPENVMAT00:
    case D3DTSS_BUMPENVMAT01:
    case D3DTSS_BUMPENVMAT10:
    case D3DTSS_BUMPENVMAT11:
    case D3DTSS_BUMPENVLSCALE:
    case D3DTSS_BUMPENVLOFFSET:
        return 0;
    case D3DTSS_TEXTURETRANSFORMFLAGS:
        return D3DTTFF_DISABLE;
    case D3DTSS_COLORARG0:
    case D3DTSS_ALPHAARG0:
    case D3DTSS_RESULTARG:
        return D3DTA_CURRENT;
    default:
        return std::nullopt;
    }
}

constexpr std::optional<std::uint32_t> sampler_register(const TextureStage& stage, std::uint32_t selector) noexcept {
    switch (selector) {
    case D3DSAMP_ADDRESSW:
        return D3DTADDRESS_WRAP;
    case D3DSAMP_BORDERCOLOR:
    case D3DSAMP_MIPMAPLODBIAS:
    case D3DSAMP_MAXMIPLEVEL:
    case D3DSAMP_SRGBTEXTURE:
    case D3DSAMP_ELEMENTINDEX:
        return 0;
    case D3DSAMP_MAXANISOTROPY:
        return 1;
    case D3DSAMP_DMAPOFFSET:
        return stage.displacement_map_offset;
    default:
        return std::nullopt;
    }
}

std::uint32_t set_stage_op(TextureStage& state, std::uint32_t selector, std::uint32_t value,
                           bool has_previous, bool dual_texture) noexcept {
    switch (selector) {
    case D3DTSS_COLOROP:
    case D3DTSS_ALPHAOP:
        if (value != D3DTOP_SELECTARG1 && value != D3DTOP_MODULATE && value != D3DTOP_DISABLE) {
            return invalid_call;
        }
        (selector == D3DTSS_COLOROP ? state.color : state.alpha).operation = value;
        return S_OK;
    case D3DTSS_COLORARG1:
    case D3DTSS_ALPHAARG1:
        if (value != D3DTA_TEXTURE) {
            return invalid_call;
        }
        (selector == D3DTSS_COLORARG1 ? state.color : state.alpha).texture_arg1 = true;
        return S_OK;
    case D3DTSS_COLORARG2:
    case D3DTSS_ALPHAARG2:
        if ((!dual_texture || value != D3DTA_CURRENT) && (has_previous || value != D3DTA_DIFFUSE)) {
            return invalid_call;
        }
        (selector == D3DTSS_COLORARG2 ? state.color : state.alpha).configured_arg2 = true;
        return S_OK;
    case D3DTSS_TEXCOORDINDEX:
        if (!dual_texture || value > static_cast<std::uint32_t>(has_previous)) {
            return invalid_call;
        }
        state.coordinate = value;
        return S_OK;
    default:
        return dual_texture && texture_stage_register(selector) == value ? S_OK : invalid_call;
    }
}

std::uint32_t set_stage_sampler(TextureStage& state, std::uint32_t selector, std::uint32_t value,
                                bool dual_texture) noexcept {
    if (dual_texture) {
        // Retain the pixel-sampler register without enabling displacement mapping.
        if (selector == D3DSAMP_DMAPOFFSET) {
            if (value != 0 && value != 256) {
                return invalid_call;
            }
            state.displacement_map_offset = value;
            return S_OK;
        }
        if (const auto current = sampler_register(state, selector)) {
            return value == *current ? S_OK : invalid_call;
        }
    }
    if (selector == D3DSAMP_MINFILTER || selector == D3DSAMP_MAGFILTER) {
        return value == D3DTEXF_POINT ? S_OK : invalid_call;
    }
    if (selector == D3DSAMP_MIPFILTER) {
        return value == D3DTEXF_NONE ? S_OK : invalid_call;
    }
    if ((selector != D3DSAMP_ADDRESSU && selector != D3DSAMP_ADDRESSV) ||
        (value != D3DTADDRESS_WRAP && value != D3DTADDRESS_CLAMP)) {
        return invalid_call;
    }
    (selector == D3DSAMP_ADDRESSU ? state.address_u : state.address_v) = value;
    return S_OK;
}

// Supported draw FVFs already contain transformed positions and vertex colors.
// Save these registers for the guest while preserving the submitted diffuse color.
struct PretransformedRenderState {
    struct Register {
        std::uint32_t selector;
        std::uint32_t initial;
        std::uint32_t alternate;
    };
    static constexpr std::array registers{
        Register{D3DRS_LIGHTING, TRUE, FALSE},
        Register{D3DRS_DIFFUSEMATERIALSOURCE, D3DMCS_COLOR1, D3DMCS_MATERIAL},
        Register{D3DRS_NORMALIZENORMALS, FALSE, TRUE},
        Register{D3DRS_FOGVERTEXMODE, D3DFOG_NONE, D3DFOG_LINEAR},
        Register{D3DRS_FOGENABLE, FALSE, FALSE},
    };
    std::array<std::uint32_t, registers.size()> values = [] {
        std::array<std::uint32_t, registers.size()> defaults{};
        for (std::size_t index = 0; index < defaults.size(); ++index) {
            defaults[index] = registers[index].initial;
        }
        return defaults;
    }();
};

struct Object {
    Interface type;
    std::uint32_t parent{};
    std::uint32_t refs{1};
    std::uint32_t next_free{};
    bool inside_scene{};
    bool implicit_surface{};
    bool texture_level_view{};
    bool bound_standalone{};
    bool refresh_paced{};
    std::uint32_t fullscreen_window{};
    std::uint32_t fvf{};
    bool texture_uploaded{};
    std::uint32_t level_zero{};
    std::unique_ptr<DeviceTransforms> transforms{};
    std::unique_ptr<D3DGAMMARAMP> gamma_ramp{};
    std::array<TextureStage, 2> texture_stages{
        TextureStage{}, TextureStage{.color = {D3DTOP_DISABLE}, .alpha = {D3DTOP_DISABLE}, .coordinate = 1},
    };
    struct StreamSource {
        std::uint32_t buffer{};
        std::uint32_t offset{};
        std::uint32_t stride{};
    } stream0{};
    struct VertexBuffer {
        std::uint32_t fvf{};
        std::uint32_t usage{};
        std::uint32_t pool{};
        std::vector<std::byte> bytes{};
    } vertex_buffer{};
    std::uint32_t declaration{};
    std::vector<D3DVERTEXELEMENT9> elements{}; // Includes the end marker.
    Win32D3d9DrawState draw_state{};
    PretransformedRenderState pretransformed_state{};
    D3DVIEWPORT9 viewport{};
    std::array<std::uint32_t, 3> attachments{}; // Color 0, depth/stencil, color 1.
    std::array<std::uint32_t, 2> current{}; // Render target zero and depth/stencil.
    Win32D3d9SurfaceDesc description{};
    std::unique_ptr<Win32D3d9Surface> surface{};
    std::unique_ptr<Win32D3d9Surface> discard_spare{};
    std::vector<std::byte> managed_bgra{};
};

constexpr auto identity_gamma_ramp = [] {
    D3DGAMMARAMP ramp{};
    for (std::size_t index = 0; index < std::size(ramp.red); ++index) {
        ramp.red[index] = ramp.green[index] = ramp.blue[index] = static_cast<WORD>(index * 257);
    }
    return ramp;
}();

void apply_gamma_ramp(const D3DGAMMARAMP& ramp, std::span<std::byte> bgra) noexcept {
    for (std::size_t offset = 0; offset < bgra.size(); offset += 4) {
        bgra[offset] = static_cast<std::byte>(ramp.blue[std::to_integer<unsigned>(bgra[offset])] >> 8);
        bgra[offset + 1] = static_cast<std::byte>(ramp.green[std::to_integer<unsigned>(bgra[offset + 1])] >> 8);
        bgra[offset + 2] = static_cast<std::byte>(ramp.red[std::to_integer<unsigned>(bgra[offset + 2])] >> 8);
    }
}

void reset_viewport(Object& device, const Win32D3d9SurfaceDesc& target) noexcept {
    device.viewport = {0, 0, target.width, target.height, 0.0f, 1.0f};
    device.draw_state.viewport_clip.reset();
}

std::uint32_t set_draw_state(Win32D3d9DrawState& state, std::uint32_t selector, std::uint32_t value) noexcept {
    switch (selector) {
    case D3DRS_ZENABLE: return value == D3DZB_TRUE ? S_OK : invalid_call;
    case D3DRS_ZWRITEENABLE:
        if (value > 1) {
            return invalid_call;
        }
        state.depth_write = value != 0;
        return S_OK;
    case D3DRS_ZFUNC:
        if (value == D3DCMP_LESS || value == D3DCMP_LESSEQUAL || value == D3DCMP_ALWAYS) {
            state.depth_compare = value;
            return S_OK;
        }
        break;
    case D3DRS_CULLMODE:
        if (value == D3DCULL_NONE || value == D3DCULL_CW || value == D3DCULL_CCW) {
            state.cull = value;
            return S_OK;
        }
        break;
    case D3DRS_ALPHABLENDENABLE:
        if (value <= 1) {
            state.alpha_blend = value != 0;
            return S_OK;
        }
        break;
    case D3DRS_SRCBLEND:
        if (value == D3DBLEND_ONE || value == D3DBLEND_SRCALPHA) {
            state.source_blend = value;
            return S_OK;
        }
        break;
    case D3DRS_DESTBLEND:
        if (value == D3DBLEND_ZERO || value == D3DBLEND_INVSRCALPHA) {
            state.destination_blend = value;
            return S_OK;
        }
        break;
    default: break;
    }
    return invalid_call;
}

struct PresentWork {
    Win32D3d9Frame frame;
    bool refresh_paced{};
};

struct ResourceLock {
    std::uint32_t object;
    std::uint32_t address;
    std::size_t size;
    bool read_only;
    std::size_t offset{};
};

constexpr std::size_t footprint(Interface type) noexcept {
    // Factory and surface interfaces have the same number of slots.
    switch (type) {
    case Interface::device: return 1;
    case Interface::texture: return 2;
    case Interface::vertex_buffer: return 3;
    case Interface::vertex_declaration: return 4;
    default: return 0;
    }
}

void write_display_mode(std::span<std::byte> result, const Win32D3d9DisplayMode& mode) {
    write32(result, offsetof(D3DDISPLAYMODE, Width), mode.width);
    write32(result, offsetof(D3DDISPLAYMODE, Height), mode.height);
    write32(result, offsetof(D3DDISPLAYMODE, RefreshRate), mode.refresh_rate);
    write32(result, offsetof(D3DDISPLAYMODE, Format), mode.format);
}

} // namespace

class Win32D3d9::Impl {
public:
    Impl(std::uint32_t address, std::uint32_t size, std::shared_ptr<Win32D3d9Backend> backend,
         Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
         std::optional<Win32D3d9DisplayMode> current_display_mode, Win32D3d9FrameSink frame_sink,
         std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen)
        : arena_begin_(address), arena_end_(std::uint64_t{address} + size), next_(address), backend_(std::move(backend)),
          draw_backend_(optional_draw_backend(backend_.get())),
          explicit_clear_backend_(optional_explicit_clear_backend(backend_.get())),
          texture_backend_(optional_texture_backend(backend_.get())),
          dual_texture_backend_(draw_backend_ && texture_backend_ ? optional_dual_texture_backend(backend_.get()) : nullptr),
          adapter_(std::move(adapter)), display_modes_(std::move(display_modes)), current_display_mode_(current_display_mode),
          frame_sink_(std::move(frame_sink)), headless_fullscreen_(std::move(headless_fullscreen)) {
        if (!address || address % 4 || !size || size % 4 || arena_end_ > 0xf1000000u || !backend_) {
            throw std::invalid_argument("D3D9 bridge requires a dedicated writable guest arena and a backend");
        }
        if (display_modes_.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw std::invalid_argument("D3D9 display mode count exceeds the guest limit");
        }
        if (headless_fullscreen_) {
            const auto& [mode, guest_window, scheduler, guest_window_is_live] = *headless_fullscreen_;
            if (!frame_sink_ || (static_cast<bool>(guest_window) == static_cast<bool>(guest_window_is_live)) ||
                !headless_fullscreen_mode_fits(mode, size) ||
                std::ranges::find(display_modes_, mode) == display_modes_.end()) {
                throw std::invalid_argument("Headless fullscreen needs an advertised X8 mode, guest window, frame sink and lock arena");
            }
            if (scheduler) {
                constexpr std::uint64_t nanos_per_second = 1'000'000'000;
                const auto period = (nanos_per_second + mode.refresh_rate - 1) / mode.refresh_rate;
                refresh_period_ = std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(period));
                update_virtual_refresh(scheduler->elapsed());
                if (!next_virtual_refresh_) {
                    throw std::invalid_argument("Headless fullscreen scheduler has an invalid starting time");
                }
            }
        }
    }

    std::uint32_t dispatch(Thunk thunk, Args args, const X86Memory& memory, PresentWork* work = nullptr);
    std::uint32_t present(Thunk thunk, Args args, const X86Memory& memory);
    [[nodiscard]] bool has_frame_sink() const noexcept { return static_cast<bool>(frame_sink_); }
    [[nodiscard]] bool has_draw_backend() const noexcept { return draw_backend_ != nullptr; }
    [[nodiscard]] bool has_explicit_clear_backend() const noexcept { return explicit_clear_backend_ != nullptr; }
    [[nodiscard]] bool has_texture_backend() const noexcept { return texture_backend_ != nullptr; }
    [[nodiscard]] std::uint32_t texture_stage_count() const noexcept {
        return dual_texture_backend_ ? 2u : static_cast<std::uint32_t>(has_texture_backend());
    }

private:
    std::span<std::byte> output(const X86Memory& memory, std::uint32_t address, std::size_t size) const;
    std::uint32_t publish(Object object, const X86Memory& memory);
    std::uint32_t add_ref(Object& object) noexcept;
    std::uint32_t release(std::uint32_t address) noexcept;
    void retire(std::uint32_t address, Object& object) noexcept;
    std::uint32_t query_interface(std::uint32_t address, Object& object, Args args, const X86Memory& memory);
    std::uint32_t make_device(Args args, const X86Memory& memory);
    std::uint32_t gamma_ramp(Object& device, Args args, bool set, const X86Memory& memory);
    std::uint32_t transform(Object& device, Args args, bool set, const X86Memory& memory);
    std::uint32_t viewport(Object& device, std::uint32_t address, bool set, const X86Memory& memory);
    std::uint32_t draw_up(Object& device, Args args, const X86Memory& memory);
    std::uint32_t draw_stream(const Object& device, Args args);
    template<typename VertexBytes>
    std::uint32_t draw_triangles(const Object& device, std::uint32_t address, std::size_t count, std::size_t stride,
                                 VertexBytes vertex_bytes);
    std::uint32_t write_device_caps(std::uint32_t type, std::uint32_t destination, const X86Memory& memory) const;
    std::uint32_t get_attachment(Object& device, std::uint32_t address, std::uint32_t destination,
                                 const X86Memory& memory, std::uint32_t missing = static_cast<std::uint32_t>(D3DERR_NOTFOUND));
    std::uint32_t set_attachment(Object& device, std::size_t index, std::uint32_t address, std::uint32_t owner);
    [[nodiscard]] bool supports_explicit_clear_depth(std::uint32_t format) const;
    void unbind_attachment(std::uint32_t address) noexcept;
    std::uint32_t clear_explicit_pair(const Object& device, Args args);
    std::uint32_t create_surface(std::uint32_t device, bool depth, Args args, const X86Memory& memory);
    std::uint32_t create_texture(Args args, const X86Memory& memory);
    [[nodiscard]] bool supports_fvf(std::uint32_t fvf) const noexcept;
    std::uint32_t set_texture(Object& device, Args args);
    std::uint32_t get_texture_level(Object& texture, Args args, const X86Memory& memory);
    std::uint32_t lock_texture(const Object& texture, std::uint32_t address, std::uint32_t destination,
                               std::uint32_t rectangle, std::uint32_t flags, const X86Memory& memory);
    std::uint32_t unlock_texture(Object& texture, std::uint32_t address, const X86Memory& memory);
    std::uint32_t write_surface_desc(const Win32D3d9SurfaceDesc& desc, bool managed, std::uint32_t destination,
                                     const X86Memory& memory) const;
    std::uint32_t make_vertex_buffer(Args args, const X86Memory& memory);
    std::uint32_t lock_vertex_buffer(const Object& buffer, Args args, const X86Memory& memory);
    std::uint32_t unlock_vertex_buffer(Object& buffer, std::uint32_t address, const X86Memory& memory);
    std::uint32_t set_stream(Object& device, Args args);
    std::uint32_t get_stream(Object& device, Args args, const X86Memory& memory);
    std::uint32_t make_declaration(Args args, const X86Memory& memory);
    std::uint32_t bind_declaration(Object& device, Args args);
    std::uint32_t read_declaration(const Object& declaration, Args args, const X86Memory& memory) const;
    std::uint32_t stretch_rect(std::uint32_t device, bool in_scene, Args args, const X86Memory& memory);
    std::uint32_t get_parent(const Object& object, std::uint32_t destination, const X86Memory& memory);
    [[nodiscard]] std::optional<std::uint32_t> lock_address(std::size_t size) const noexcept;
    [[nodiscard]] std::optional<std::size_t> lock_index(std::uint32_t address) const noexcept;
    [[nodiscard]] bool is_locked(std::uint32_t address) const noexcept { return lock_index(address).has_value(); }
    void finish_present(bool accepted);
    void update_virtual_refresh(std::chrono::nanoseconds accepted) noexcept;
    [[nodiscard]] std::optional<std::chrono::nanoseconds> await_virtual_refresh();
    std::uint32_t capture_backbuffer(const Object& color, std::size_t size, Win32D3d9Frame& frame);
    std::uint32_t lock_backbuffer(const Object& color, Args args, const X86Memory& memory);
    std::uint32_t unlock_backbuffer(Object& color, std::uint32_t address, const X86Memory& memory);
    [[nodiscard]] bool supports_headless_fullscreen() const;
    [[nodiscard]] bool accepts_fullscreen_window(std::uint32_t guest_window) const noexcept;

    std::uint32_t arena_begin_;
    std::uint64_t arena_end_;
    std::uint64_t next_;
    std::array<std::uint32_t, 5> free_{};
    std::size_t managed_texture_bytes_{};
    std::size_t vertex_buffer_bytes_{};
    std::shared_ptr<Win32D3d9Backend> backend_;
    Win32D3d9DrawBackend* const draw_backend_;
    Win32D3d9ExplicitClearBackend* const explicit_clear_backend_;
    Win32D3d9TextureBackend* const texture_backend_;
    Win32D3d9DualTextureBackend* const dual_texture_backend_;
    Win32D3d9AdapterIdentity adapter_;
    const std::vector<Win32D3d9DisplayMode> display_modes_;
    const std::optional<Win32D3d9DisplayMode> current_display_mode_;
    const Win32D3d9FrameSink frame_sink_;
    const std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen_;
    std::chrono::nanoseconds refresh_period_{};
    std::optional<std::chrono::nanoseconds> next_virtual_refresh_;
    std::unordered_map<std::uint32_t, Object> objects_;
    std::mutex dispatch_mutex_;
    std::recursive_mutex present_mutex_;
    bool delivering_frame_{};
    std::array<std::optional<ResourceLock>, 2> resource_locks_{};
    std::optional<std::uint32_t> presenting_device_;
};

std::span<std::byte> Win32D3d9::Impl::output(const X86Memory& memory, std::uint32_t address, std::size_t size) const {
    if (address < arena_end_ && std::uint64_t{address} + size > arena_begin_) {
        throw X86MemoryFault("D3D9 output overlaps its object arena", {X86MemoryAccess::write, address, size});
    }
    return memory.write(address, size);
}

std::uint32_t Win32D3d9::Impl::publish(Object object, const X86Memory& memory) {
    const auto slots = static_cast<std::uint32_t>(slot_counts[static_cast<std::size_t>(object.type)]);
    const auto bytes = (slots + 1) * 4;
    auto& free = free_[footprint(object.type)];
    auto limit = arena_end_;
    for (const auto& lock : resource_locks_) {
        if (lock) {
            limit = std::min(limit, std::uint64_t{lock->address});
        }
    }
    if (!free && bytes > limit - next_) {
        throw std::bad_alloc();
    }
    const auto address = free ? free : static_cast<std::uint32_t>(next_);
    auto storage = memory.write(address, bytes);
    write32(storage, 0, address + 4);
    for (std::uint32_t slot = 0; slot < slots; ++slot) {
        write32(storage, 4 + slot * 4, token(object.type, slot));
    }
    const auto parent = object.parent;
    const bool retain_parent = parent && object.refs;
    if (free) {
        auto& retired = objects_.find(address)->second;
        free = retired.next_free;
        retired = std::move(object);
    } else {
        objects_.emplace(address, std::move(object));
        next_ += bytes;
    }
    if (retain_parent) {
        add_ref(objects_.at(parent));
    }
    return address;
}

std::uint32_t Win32D3d9::Impl::add_ref(Object& object) noexcept {
    if (object.refs != std::numeric_limits<std::uint32_t>::max()) {
        ++object.refs;
    }
    return object.refs;
}

std::uint32_t Win32D3d9::Impl::release(std::uint32_t address) noexcept {
    auto& object = objects_.find(address)->second;
    const auto refs = --object.refs;
    if (!refs) {
        const auto parent = object.parent;
        if (object.implicit_surface || object.bound_standalone) {
            if (const auto locked = lock_index(address)) {
                resource_locks_[*locked].reset();
            }
            // Device-owned storage survives zero public refs. Dropping its
            // external parent pin can retire both device and attachment.
            release(parent);
            return 0;
        }
        for (auto& stage : object.texture_stages) {
            unbind_attachment(std::exchange(stage.texture, 0u));
        }
        unbind_attachment(std::exchange(object.stream0.buffer, 0u));
        unbind_attachment(std::exchange(object.declaration, 0u));
        for (auto& current : object.current) {
            unbind_attachment(std::exchange(current, 0u));
        }
        for (auto& attachment : object.attachments) {
            if (attachment) {
                retire(attachment, objects_.at(attachment));
                attachment = 0;
            }
        }
        retire(address, object);
        if (parent) {
            release(parent);
        }
    }
    return refs;
}

void Win32D3d9::Impl::retire(std::uint32_t address, Object& object) noexcept {
    if (presenting_device_ == address) {
        presenting_device_.reset();
    }
    if (const auto locked = lock_index(address)) {
        resource_locks_[*locked].reset();
    }
    if (const auto level = std::exchange(object.level_zero, 0u)) {
        retire(level, objects_.at(level));
    }
    object.parent = 0;
    object.bound_standalone = false;
    object.texture_level_view = false;
    managed_texture_bytes_ -= object.managed_bgra.size();
    vertex_buffer_bytes_ -= object.vertex_buffer.bytes.size();
    std::vector<std::byte>{}.swap(object.managed_bgra);
    std::vector<std::byte>{}.swap(object.vertex_buffer.bytes);
    std::vector<D3DVERTEXELEMENT9>{}.swap(object.elements);
    object.surface.reset();
    object.discard_spare.reset();
    object.transforms.reset();
    object.gamma_ramp.reset();
    auto& free = free_[footprint(object.type)];
    object.next_free = std::exchange(free, address);
}

std::uint32_t Win32D3d9::Impl::query_interface(std::uint32_t address, Object& object, Args args, const X86Memory& memory) {
    GUID iid{};
    const auto bytes = memory.read(args[1], sizeof(iid));
    const auto result = output(memory, args[2], 4);
    std::memcpy(&iid, bytes.data(), sizeof(iid));
    if (!supports_iid(object.type, iid)) {
        write32(result, 0, 0);
        return static_cast<std::uint32_t>(E_NOINTERFACE);
    }
    add_ref(object.texture_level_view ? objects_.at(object.parent) : object);
    write32(result, 0, address);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::get_parent(const Object& object, std::uint32_t destination, const X86Memory& memory) {
    const auto result = output(memory, destination, 4);
    const auto owner = object.texture_level_view ? objects_.at(object.parent).parent : object.parent;
    add_ref(objects_.at(owner));
    write32(result, 0, owner);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::gamma_ramp(Object& device, Args args, bool set, const X86Memory& memory) {
    const auto address = args[set ? 3 : 2];
    if (!device.fullscreen_window || args[1] || !address) {
        return invalid_call;
    }
    if (set) {
        if (args[2] != D3DSGR_NO_CALIBRATION && args[2] != D3DSGR_CALIBRATE) {
            return invalid_call;
        }
        // Virtual output has no physical calibrator. Both flags use the guest's supplied ramp.
        const auto input = memory.read(address, sizeof(D3DGAMMARAMP));
        if (!device.gamma_ramp) {
            device.gamma_ramp = std::make_unique<D3DGAMMARAMP>();
        }
        std::memcpy(device.gamma_ramp.get(), input.data(), input.size());
    } else {
        const auto result = output(memory, address, sizeof(D3DGAMMARAMP));
        const auto& ramp = device.gamma_ramp ? *device.gamma_ramp : identity_gamma_ramp;
        std::memcpy(result.data(), &ramp, result.size());
    }
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::transform(Object& device, Args args, bool set, const X86Memory& memory) {
    const auto selector = std::ranges::find(stored_transforms, args[1]);
    if (selector == stored_transforms.end() || !args[2]) {
        return invalid_call;
    }
    const auto index = static_cast<std::size_t>(selector - stored_transforms.begin());
    if (set) {
        const auto input = memory.read(args[2], sizeof(MatrixWords));
        if (!device.transforms) {
            device.transforms = std::make_unique<DeviceTransforms>();
            device.transforms->fill(identity_matrix);
        }
        std::memcpy((*device.transforms)[index].data(), input.data(), input.size());
    } else {
        const auto result = output(memory, args[2], sizeof(MatrixWords));
        const auto& matrix = device.transforms ? (*device.transforms)[index] : identity_matrix;
        std::memcpy(result.data(), matrix.data(), result.size());
    }
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::viewport(Object& device, std::uint32_t address, bool set, const X86Memory& memory) {
    if (!address || !device.current[0]) {
        return invalid_call;
    }
    if (!set) {
        const auto result = output(memory, address, sizeof(D3DVIEWPORT9));
        std::memcpy(result.data(), &device.viewport, result.size());
        return S_OK;
    }
    D3DVIEWPORT9 value{};
    const auto input = memory.read(address, sizeof(value));
    std::memcpy(&value, input.data(), input.size());
    const auto& target = objects_.at(device.current[0]).description;
    const auto right = std::uint64_t{value.X} + value.Width;
    const auto bottom = std::uint64_t{value.Y} + value.Height;
    if (!value.Width || !value.Height || right > target.width || bottom > target.height ||
        !(value.MinZ >= 0.0f && value.MinZ < value.MaxZ && value.MaxZ <= 1.0f)) {
        return invalid_call;
    }
    device.viewport = value;
    if (value.X || value.Y || right != target.width || bottom != target.height) {
        device.draw_state.viewport_clip = Win32D3d9Rect{static_cast<std::int32_t>(value.X),
            static_cast<std::int32_t>(value.Y), static_cast<std::int32_t>(right), static_cast<std::int32_t>(bottom)};
    } else {
        device.draw_state.viewport_clip.reset();
    }
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::make_device(Args args, const X86Memory& memory) {
    const auto result = output(memory, args[6], 4);
    write32(result, 0, 0);
    const auto presentation = memory.read(args[5], 56);
    const auto flags = read32(presentation, 44);
    const bool windowed = read32(presentation, 32) != 0;
    constexpr auto lockable_flag = static_cast<std::uint32_t>(D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
    constexpr auto unavailable = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    if (args[1] != D3DADAPTER_DEFAULT || args[2] != D3DDEVTYPE_HAL || (!windowed && !headless_fullscreen_) ||
        read32(presentation, 16) != D3DMULTISAMPLE_NONE || read32(presentation, 20)) {
        return invalid_call;
    }
    if (!read32(presentation, 36)) {
        if (!windowed) {
            return invalid_call;
        }
        if (flags & lockable_flag) {
            return unavailable;
        }
        write32(result, 0, publish({.type = Interface::device, .parent = args[0]}, memory));
        return S_OK;
    }

    const auto width = read32(presentation, 0);
    const auto height = read32(presentation, 4);
    const auto backbuffers = read32(presentation, 12);
    const auto color_format = read32(presentation, 8);
    const auto depth_format = read32(presentation, 40);
    const auto device_window = read32(presentation, 28);
    const auto refresh = read32(presentation, 48);
    const auto interval = read32(presentation, 52);
    const bool refresh_paced = !windowed && interval == D3DPRESENT_INTERVAL_ONE;
    // Per-bridge dispatch serialization covers the multithreaded profile.
    const auto behavior = args[4] & ~static_cast<std::uint32_t>(D3DCREATE_MULTITHREADED);
    constexpr auto max_dimension = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    if (!width || !height || width > max_dimension || height > max_dimension ||
        behavior != D3DCREATE_SOFTWARE_VERTEXPROCESSING || (backbuffers != 1 && backbuffers != 2) ||
        read32(presentation, 24) != D3DSWAPEFFECT_DISCARD || (flags & ~lockable_flag)) {
        return invalid_call;
    }
    if (windowed) {
        if (args[3] || device_window || refresh || interval) {
            return invalid_call;
        }
        if (!supports_windowed_pair(color_format, depth_format) || (depth_format != D3DFMT_D24S8 && backbuffers != 1) ||
            (packed_color_format(color_format) && (backbuffers != 1 || flags || !frame_sink_)) ||
            !current_display_mode_ || current_display_mode_->format != D3DFMT_X8R8G8B8 ||
            !backend_->supports_attachment_pair(color_format, depth_format)) {
            return unavailable;
        }
    } else {
        const auto& mode = headless_fullscreen_->mode;
        if (!device_window || args[3] != device_window || backbuffers != 2 || flags != lockable_flag ||
            (interval != D3DPRESENT_INTERVAL_IMMEDIATE && !(refresh_paced && headless_fullscreen_->scheduler)) ||
            width != mode.width || height != mode.height ||
            (refresh && refresh != mode.refresh_rate) || !accepts_fullscreen_window(device_window)) {
            return invalid_call;
        }
        if (color_format != mode.format || depth_format != D3DFMT_D24S8 || !supports_headless_fullscreen()) {
            return unavailable;
        }
    }
    const bool lockable = (flags & lockable_flag) != 0;
    const auto lock_size = lockable ? Win32D3d9Frame::bgra_size(width, height) : std::nullopt;
    if (lockable && (!lock_size || !backend_->supports_lockable_backbuffer(color_format))) {
        return unavailable;
    }
    const auto attachment_count = backbuffers + 1;
    const Win32D3d9SurfaceDesc color{.width = width, .height = height, .format = color_format,
                                    .implicit_color = true, .lockable = lockable};
    const std::array descriptions{color, Win32D3d9SurfaceDesc{width, height, depth_format, true}, color};
    std::array<std::unique_ptr<Win32D3d9Surface>, 3> surfaces;
    for (std::size_t index = 0; index < attachment_count; ++index) {
        surfaces[index] = backend_->create_surface(descriptions[index]);
        if (!surfaces[index]) {
            return unavailable;
        }
    }
    const auto cleared = backend_->clear_attachment_pair(*surfaces[0], *surfaces[1]).value_or(unavailable);
    if (cleared != S_OK) {
        return cleared;
    }
    std::unique_ptr<Win32D3d9Surface> discard_spare;
    if (backbuffers == 2) {
        discard_spare = backend_->create_surface(color);
        if (!discard_spare) {
            return unavailable;
        }
        for (auto* additional : {surfaces[2].get(), discard_spare.get()}) {
            const auto status = backend_->clear_attachment_pair(*additional, *surfaces[1]).value_or(unavailable);
            if (status != S_OK) {
                return status;
            }
        }
    }
    const auto device = publish({.type = Interface::device, .parent = args[0],
                                 .refresh_paced = refresh_paced,
                                 .fullscreen_window = windowed ? 0u : device_window,
                                 .discard_spare = std::move(discard_spare)}, memory);
    try {
        for (std::size_t index = 0; index < attachment_count; ++index) {
            const auto attachment = publish({.type = Interface::surface, .parent = device, .refs = 0,
                .implicit_surface = true, .description = descriptions[index], .surface = std::move(surfaces[index])}, memory);
            objects_.at(device).attachments[index] = attachment;
        }
        if (lock_size) {
            const auto bytes = *lock_size * backbuffers;
            if (bytes > arena_end_ - next_) {
                throw std::bad_alloc();
            }
            static_cast<void>(memory.write(static_cast<std::uint32_t>(arena_end_ - bytes), bytes));
        }
    } catch (...) {
        release(device);
        throw;
    }
    auto& published = objects_.at(device);
    published.current = {published.attachments[0], published.attachments[1]};
    reset_viewport(published, color);
    write32(result, 0, device);
    return S_OK;
}

bool Win32D3d9::Impl::supports_headless_fullscreen() const {
    return headless_fullscreen_ && backend_->supports_attachment_pair(D3DFMT_X8R8G8B8, D3DFMT_D24S8) &&
           backend_->supports_lockable_backbuffer(D3DFMT_X8R8G8B8);
}

template<typename VertexBytes>
std::uint32_t Win32D3d9::Impl::draw_triangles(const Object& device, std::uint32_t address, std::size_t count,
                                            std::size_t stride, VertexBytes vertex_bytes) {
    const auto [render_target, depth_target, secondary] = device.attachments;
    const bool virtual_fullscreen = device.fullscreen_window != 0;
    const bool textured_fvf = device.fvf == xyzrhw_diffuse_tex1_fvf || device.fvf == xyzrhw_diffuse_tex2_fvf;
    const auto vertex_size = vertex_size_for_fvf(device.fvf);
    if (!draw_backend_ || !device.inside_scene || !device.fvf ||
        !render_target || !depth_target || is_locked(render_target) || presenting_device_ == address ||
        device.current[0] != render_target || device.current[1] != depth_target ||
        stride < vertex_size) {
        return invalid_call;
    }
    if (virtual_fullscreen) {
        if (!headless_fullscreen_ || !secondary || !device.discard_spare ||
            !accepts_fullscreen_window(device.fullscreen_window)) {
            return invalid_call;
        }
    } else if (secondary) {
        return invalid_call;
    }
    const auto& color = objects_.at(render_target);
    const auto& depth = objects_.at(depth_target);
    const auto color_format = color.description.format;
    if (!color.surface || !depth.surface || !color.implicit_surface || !depth.implicit_surface ||
        (color_format != D3DFMT_A8R8G8B8 && color_format != D3DFMT_X8R8G8B8) ||
        (virtual_fullscreen && color_format != D3DFMT_X8R8G8B8) || depth.description.format != D3DFMT_D24S8) {
        return invalid_call;
    }

    const auto& [first, second] = device.texture_stages;
    const bool dual = second.color.operation != D3DTOP_DISABLE;
    if (dual && (!dual_texture_backend_ || device.fvf != xyzrhw_diffuse_tex2_fvf || first.disabled())) {
        return invalid_call;
    }
    std::array<const Win32D3d9Surface*, 2> textures{};
    std::array<Win32D3d9TextureCombiner, 2> combiners{};
    const auto active_stages = first.disabled() ? 0u : (dual ? 2u : 1u);
    if (textured_fvf) {
        if (!texture_backend_) {
            return invalid_call;
        }
        for (std::size_t index = 0; index < active_stages; ++index) {
            const auto& stage = device.texture_stages[index];
            const auto selected = stage.point_combiner(index != 0);
            if (!selected || !stage.texture || is_locked(stage.texture)) {
                return invalid_call;
            }
            const auto& bound = objects_.at(stage.texture);
            if (!bound.texture_uploaded) {
                return invalid_call;
            }
            textures[index] = bound.surface.get();
            combiners[index] = *selected;
        }
    } else if (first.texture && !first.disabled()) {
        return invalid_call;
    }

    const auto input_size = (count - 1) * std::uint64_t{stride} + vertex_size;
    const auto bytes = vertex_bytes(input_size);
    if (bytes.size() != input_size) {
        return invalid_call;
    }
    constexpr float minimum = -0.5f;
    const auto right = static_cast<float>(color.description.width) - 0.5f;
    const auto bottom = static_cast<float>(color.description.height) - 0.5f;
    const auto decode_and_draw = [&]<typename Vertex>() -> std::uint32_t {
        constexpr bool with_two_uvs = std::is_same_v<Vertex, Win32D3d9XyzrhwDiffuseDualTextureVertex>;
        constexpr bool with_uv = with_two_uvs || std::is_same_v<Vertex, Win32D3d9XyzrhwDiffuseTextureVertex>;
        std::vector<Vertex> vertices;
        vertices.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const auto vertex = bytes.subspan(index * stride, vertex_size);
            const auto component = [&](std::size_t byte_offset) {
                return std::bit_cast<float>(read32(vertex, byte_offset));
            };
            const Win32D3d9XyzrhwDiffuseVertex decoded{
                component(0), component(4), component(8), component(12), read32(vertex, 16),
            };
            if (!(decoded.x >= minimum && decoded.x <= right && decoded.y >= minimum && decoded.y <= bottom &&
                  decoded.z >= 0.0f && decoded.z <= 1.0f) || decoded.rhw != 1.0f) {
                return invalid_call;
            }
            if constexpr (with_uv) {
                const auto u = component(20);
                const auto v = component(24);
                constexpr auto limit = win32_d3d9_stage0_texture_uv_bound;
                if (!(u >= -limit && u <= limit && v >= -limit && v <= limit)) {
                    return invalid_call;
                }
                if constexpr (with_two_uvs) {
                    const auto offset = 20 + 8 * second.coordinate;
                    const auto u1 = component(offset);
                    const auto v1 = component(offset + 4);
                    if (!(u1 >= -limit && u1 <= limit && v1 >= -limit && v1 <= limit)) {
                        return invalid_call;
                    }
                    vertices.push_back({decoded.x, decoded.y, decoded.z, decoded.rhw, decoded.diffuse, u, v, u1, v1});
                } else {
                    vertices.push_back({decoded.x, decoded.y, decoded.z, decoded.rhw, decoded.diffuse, u, v});
                }
            } else {
                vertices.push_back(decoded);
            }
        }
        if constexpr (with_two_uvs) {
            return dual_texture_backend_->draw_primitive_up_dual_texture(*color.surface, *depth.surface, textures,
                                                                       vertices, device.draw_state, combiners);
        } else if constexpr (with_uv) {
            return texture_backend_->draw_primitive_up_texture(*color.surface, *depth.surface, textures[0], vertices,
                                                               device.draw_state, combiners[0]);
        } else {
            return draw_backend_->draw_primitive_up(*color.surface, *depth.surface, vertices, device.draw_state);
        }
    };
    if (dual) {
        return decode_and_draw.template operator()<Win32D3d9XyzrhwDiffuseDualTextureVertex>();
    }
    return textured_fvf ? decode_and_draw.template operator()<Win32D3d9XyzrhwDiffuseTextureVertex>()
                        : decode_and_draw.template operator()<Win32D3d9XyzrhwDiffuseVertex>();
}

std::uint32_t Win32D3d9::Impl::draw_up(Object& device, Args args, const X86Memory& memory) {
    const auto stride = vertex_size_for_fvf(device.fvf);
    if (args[1] != D3DPT_TRIANGLELIST || args[2] == 0 || args[2] > max_draw_triangles || !args[3] || args[4] != stride) {
        return invalid_call;
    }
    const auto status = draw_triangles(device, args[0], std::size_t{args[2]} * 3, stride, [&](std::uint64_t size) {
        return memory.read(args[3], static_cast<std::size_t>(size));
    });
    if (status == S_OK) {
        // DrawPrimitiveUP clears stream zero, including its offset and stride.
        unbind_attachment(std::exchange(device.stream0, {}).buffer);
    }
    return status;
}

std::uint32_t Win32D3d9::Impl::draw_stream(const Object& device, Args args) {
    const auto [address, offset, stride] = device.stream0;
    if (args[1] != D3DPT_TRIANGLELIST || args[3] == 0 || args[3] > max_draw_triangles || !address ||
        is_locked(address)) {
        return invalid_call;
    }
    const std::span<const std::byte> bytes = objects_.at(address).vertex_buffer.bytes;
    const auto start = std::uint64_t{args[2]} * stride + offset;
    if (start >= bytes.size()) {
        return invalid_call;
    }
    return draw_triangles(device, args[0], std::size_t{args[3]} * 3, stride, [&](std::uint64_t size) {
        return size <= bytes.size() - start ? bytes.subspan(static_cast<std::size_t>(start), static_cast<std::size_t>(size))
                                            : std::span<const std::byte>{};
    });
}

std::uint32_t Win32D3d9::Impl::write_device_caps(std::uint32_t type, std::uint32_t destination,
                                               const X86Memory& memory) const {
    if (!destination) {
        return bad_pointer;
    }
    const auto caps = output(memory, destination, sizeof(D3DCAPS9));
    std::ranges::fill(caps, std::byte{});
    switch (type) {
    case D3DDEVTYPE_HAL:
        write32(caps, offsetof(D3DCAPS9, DeviceType), D3DDEVTYPE_HAL);
        write32(caps, offsetof(D3DCAPS9, AdapterOrdinal), D3DADAPTER_DEFAULT);
        if (has_texture_backend() && has_draw_backend()) {
            write32(caps, offsetof(D3DCAPS9, MaxTextureWidth), win32_d3d9_stage0_texture_max_extent);
            write32(caps, offsetof(D3DCAPS9, MaxTextureHeight), win32_d3d9_stage0_texture_max_extent);
            write32(caps, offsetof(D3DCAPS9, MaxTextureBlendStages), texture_stage_count());
            write32(caps, offsetof(D3DCAPS9, MaxSimultaneousTextures), texture_stage_count());
            write32(caps, offsetof(D3DCAPS9, TextureCaps), D3DPTEXTURECAPS_ALPHA);
            write32(caps, offsetof(D3DCAPS9, TextureFilterCaps), D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT);
            write32(caps, offsetof(D3DCAPS9, TextureAddressCaps), D3DPTADDRESSCAPS_CLAMP);
        }
        if (supports_headless_fullscreen()) {
            const auto intervals = D3DPRESENT_INTERVAL_IMMEDIATE |
                (headless_fullscreen_->scheduler ? D3DPRESENT_INTERVAL_ONE : 0u);
            write32(caps, offsetof(D3DCAPS9, Caps2), D3DCAPS2_FULLSCREENGAMMA);
            write32(caps, offsetof(D3DCAPS9, PresentationIntervals), intervals);
        }
        return S_OK;
    case D3DDEVTYPE_REF:
    case D3DDEVTYPE_SW:
    case D3DDEVTYPE_NULLREF:
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    default:
        return static_cast<std::uint32_t>(D3DERR_INVALIDDEVICE);
    }
}

bool Win32D3d9::Impl::accepts_fullscreen_window(std::uint32_t guest_window) const noexcept {
    try {
        if (headless_fullscreen_->guest_window_is_live) {
            return headless_fullscreen_->guest_window_is_live(guest_window);
        }
        return guest_window == headless_fullscreen_->guest_window;
    } catch (...) {
        return false;
    }
}

std::uint32_t Win32D3d9::Impl::get_attachment(Object& device, std::uint32_t address, std::uint32_t destination,
                                             const X86Memory& memory, std::uint32_t missing) {
    const auto result = output(memory, destination, 4);
    write32(result, 0, address);
    if (!address) {
        return missing;
    }
    auto& surface = objects_.at(address);
    if (!surface.refs) {
        add_ref(device);
    }
    add_ref(surface);
    return S_OK;
}

void Win32D3d9::Impl::unbind_attachment(std::uint32_t address) noexcept {
    if (!address) {
        return;
    }
    auto& attachment = objects_.at(address);
    if (std::exchange(attachment.bound_standalone, false) && !attachment.refs) {
        retire(address, attachment);
    }
}

std::uint32_t Win32D3d9::Impl::set_attachment(Object& device, std::size_t index, std::uint32_t address, std::uint32_t owner) {
    if (!explicit_clear_backend_ || device.fullscreen_window || device.attachments[2] ||
        !device.attachments[0] || !device.attachments[1] || is_locked(device.attachments[0]) ||
        presenting_device_ == owner || (!address && index == 0)) {
        return invalid_call;
    }
    const auto& implicit_color = objects_.at(device.attachments[0]).description;
    const auto& implicit_depth = objects_.at(device.attachments[1]).description;
    if ((implicit_color.format != D3DFMT_A8R8G8B8 && implicit_color.format != D3DFMT_X8R8G8B8) ||
        implicit_depth.format != D3DFMT_D24S8) {
        return invalid_call;
    }
    if (address) {
        const auto candidate = objects_.find(address);
        if (candidate == objects_.end() || candidate->second.type != Interface::surface ||
            !candidate->second.refs || !candidate->second.surface ||
            candidate->second.parent != owner || is_locked(address)) {
            return invalid_call;
        }
        auto& surface = candidate->second;
        const auto& desc = surface.description;
        const bool depth = index == 1;
        const bool explicit_format = depth ? supports_explicit_clear_depth(desc.format) : desc.format == D3DFMT_A8;
        if (desc.depth_stencil != depth || desc.width != implicit_color.width || desc.height != implicit_color.height ||
            (surface.implicit_surface ? address != device.attachments[index]
                                      : (desc.discardable || !explicit_format))) {
            return invalid_call;
        }
        if (!surface.implicit_surface) {
            surface.bound_standalone = true;
        }
        if (index == 0) {
            reset_viewport(device, desc);
        }
    }
    const auto previous = std::exchange(device.current[index], address);
    if (previous != address) {
        unbind_attachment(previous);
    }
    return S_OK;
}

bool Win32D3d9::Impl::supports_explicit_clear_depth(std::uint32_t format) const {
    return explicit_clear_backend_ &&
        std::ranges::find(explicit_clear_depth_formats, format) != explicit_clear_depth_formats.end() &&
        explicit_clear_backend_->supports_explicit_alpha_depth_clear(format);
}

std::uint32_t Win32D3d9::Impl::clear_explicit_pair(const Object& device, Args args) {
    constexpr std::uint32_t color_and_depth = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER;
    const bool clears_stencil = args[3] == (color_and_depth | D3DCLEAR_STENCIL);
    const auto z = std::bit_cast<float>(args[5]);
    if (!explicit_clear_backend_ || args[1] || args[2] || (args[3] != color_and_depth && !clears_stencil) ||
        (clears_stencil ? args[6] > std::numeric_limits<std::uint8_t>::max() : args[6] != 0) ||
        !(z >= 0.0f && z <= 1.0f) || !device.current[0] || !device.current[1] || device.draw_state.viewport_clip ||
        is_locked(device.attachments[0]) || presenting_device_ == args[0]) {
        return invalid_call;
    }
    const auto& color = objects_.at(device.current[0]);
    const auto& depth = objects_.at(device.current[1]);
    if (!color.bound_standalone || !depth.bound_standalone ||
        color.description.format != D3DFMT_A8 || (clears_stencil && depth.description.format != D3DFMT_D24S8)) {
        return invalid_call;
    }
    const auto stencil = clears_stencil ? std::optional{static_cast<std::uint8_t>(args[6])} : std::nullopt;
    return explicit_clear_backend_->clear_explicit_alpha_depth(*color.surface, *depth.surface, args[4], z, stencil);
}

std::uint32_t Win32D3d9::Impl::create_surface(std::uint32_t device, bool depth, Args args, const X86Memory& memory) {
    const auto result = output(memory, args[7], 4);
    write32(result, 0, 0);
    constexpr auto max_dimension = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    if (!args[1] || !args[2] || args[1] > max_dimension || args[2] > max_dimension ||
        !supports_format(args[3], depth) || args[4] != D3DMULTISAMPLE_NONE || args[5] || (!depth && args[6]) || args[8]) {
        return invalid_call;
    }
    const Win32D3d9SurfaceDesc description{args[1], args[2], args[3], depth, depth && args[6] != 0};
    auto surface = backend_->create_surface(description);
    if (!surface) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    write32(result, 0, publish({.type = Interface::surface, .parent = device, .description = description,
                               .surface = std::move(surface)}, memory));
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::create_texture(Args args, const X86Memory& memory) {
    const auto result = output(memory, args[7], 4);
    write32(result, 0, 0);
    const auto width = args[1];
    const auto height = args[2];
    if (!texture_backend_ || !width || !height || width > win32_d3d9_stage0_texture_max_extent ||
        height > win32_d3d9_stage0_texture_max_extent || args[3] != 1 || args[4] ||
        args[5] != D3DFMT_A8R8G8B8 || args[6] != D3DPOOL_MANAGED || args[8]) {
        return invalid_call;
    }
    const auto size = std::size_t{width} * height * 4;
    if (size > max_managed_texture_bytes - managed_texture_bytes_) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    }
    auto texture = texture_backend_->create_texture(width, height);
    if (!texture) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    const auto address = publish({.type = Interface::texture, .parent = args[0],
        .description = {width, height, D3DFMT_A8R8G8B8}, .surface = std::move(texture),
        .managed_bgra = std::vector<std::byte>(size)}, memory);
    managed_texture_bytes_ += size;
    write32(result, 0, address);
    return S_OK;
}

bool Win32D3d9::Impl::supports_fvf(std::uint32_t fvf) const noexcept {
    return fvf == xyzrhw_diffuse_fvf || (texture_backend_ && fvf == xyzrhw_diffuse_tex1_fvf) ||
           (dual_texture_backend_ && fvf == xyzrhw_diffuse_tex2_fvf);
}

std::uint32_t Win32D3d9::Impl::set_texture(Object& device, Args args) {
    if (args[1] >= texture_stage_count()) {
        return invalid_call;
    }
    if (args[2]) {
        const auto entry = objects_.find(args[2]);
        if (entry == objects_.end() || entry->second.type != Interface::texture || entry->second.parent != args[0] ||
            !entry->second.surface || !entry->second.refs) {
            return invalid_call;
        }
        entry->second.bound_standalone = true;
    }
    const auto previous = std::exchange(device.texture_stages[args[1]].texture, args[2]);
    if (previous && std::ranges::none_of(device.texture_stages, [previous](const TextureStage& stage) {
        return stage.texture == previous;
    })) {
        unbind_attachment(previous);
    }
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::get_texture_level(Object& texture, Args args, const X86Memory& memory) {
    if (!args[2]) {
        return invalid_call;
    }
    const auto result = output(memory, args[2], sizeof(std::uint32_t));
    write32(result, 0, 0);
    if (args[1]) {
        return invalid_call;
    }
    if (!texture.level_zero) {
        // The level has its own guest interface and shares the texture reference count.
        texture.level_zero = publish({.type = Interface::surface, .parent = args[0], .refs = 0,
                                      .texture_level_view = true, .description = texture.description}, memory);
    }
    add_ref(texture);
    write32(result, 0, texture.level_zero);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::lock_texture(const Object& texture, std::uint32_t address, std::uint32_t destination,
                                           std::uint32_t rectangle, std::uint32_t flags, const X86Memory& memory) {
    const auto vacant = std::ranges::find_if(resource_locks_, [](const auto& lock) { return !lock; });
    if (rectangle || (flags && flags != D3DLOCK_READONLY) || is_locked(address) ||
        vacant == resource_locks_.end()) {
        return invalid_call;
    }
    const auto result = output(memory, destination, guest_locked_rect_size);
    const auto bits = lock_address(texture.managed_bgra.size());
    if (!bits) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    }
    const auto staging = memory.write(*bits, texture.managed_bgra.size());
    std::ranges::copy(texture.managed_bgra, staging.begin());
    *vacant = ResourceLock{address, *bits, texture.managed_bgra.size(), flags == D3DLOCK_READONLY};
    write32(result, 0, texture.description.width * 4);
    write32(result, sizeof(std::uint32_t), *bits);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::unlock_texture(Object& texture, std::uint32_t address, const X86Memory& memory) {
    const auto locked = lock_index(address);
    if (!locked) {
        return invalid_call;
    }
    auto& lock = resource_locks_[*locked];
    if (!lock->read_only) {
        const auto pixels = memory.read(lock->address, lock->size);
        const auto status = texture_backend_->upload_texture(*texture.surface, pixels);
        if (status != S_OK) {
            return status;
        }
        std::ranges::copy(pixels, texture.managed_bgra.begin());
        texture.texture_uploaded = true;
    }
    lock.reset();
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::write_surface_desc(const Win32D3d9SurfaceDesc& desc, bool managed,
                                                 std::uint32_t destination, const X86Memory& memory) const {
    const auto usage = managed ? 0u : static_cast<std::uint32_t>(
        desc.depth_stencil ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET);
    const std::array description{
        desc.format, static_cast<std::uint32_t>(D3DRTYPE_SURFACE), usage,
        static_cast<std::uint32_t>(managed ? D3DPOOL_MANAGED : D3DPOOL_DEFAULT),
        static_cast<std::uint32_t>(D3DMULTISAMPLE_NONE), std::uint32_t{0}, desc.width, desc.height,
    };
    const auto result = output(memory, destination, sizeof(description));
    std::memcpy(result.data(), description.data(), sizeof(description));
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::make_vertex_buffer(Args args, const X86Memory& memory) {
    const auto result = output(memory, args[5], sizeof(std::uint32_t));
    write32(result, 0, 0);
    const auto size = args[1];
    const auto usage = args[2];
    const auto fvf = args[3];
    const auto pool = args[4];
    if (!size || (usage && usage != D3DUSAGE_WRITEONLY) || (pool != D3DPOOL_MANAGED && pool != D3DPOOL_DEFAULT) ||
        (fvf && !supports_fvf(fvf)) || args[6]) {
        return invalid_call;
    }
    if (size > max_vertex_buffer_bytes - vertex_buffer_bytes_) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    }
    const auto address = publish({.type = Interface::vertex_buffer, .parent = args[0],
        .vertex_buffer = {fvf, usage, pool, std::vector<std::byte>(size)}}, memory);
    vertex_buffer_bytes_ += size;
    write32(result, 0, address);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::lock_vertex_buffer(const Object& buffer, Args args, const X86Memory& memory) {
    const std::span<const std::byte> bytes = buffer.vertex_buffer.bytes;
    const auto offset = args[1];
    const auto flags = args[4];
    const auto vacant = std::ranges::find_if(resource_locks_, [](const auto& lock) { return !lock; });
    if (offset >= bytes.size() || (flags && flags != D3DLOCK_READONLY) ||
        (flags == D3DLOCK_READONLY && buffer.vertex_buffer.usage == D3DUSAGE_WRITEONLY) ||
        is_locked(args[0]) || vacant == resource_locks_.end()) {
        return invalid_call;
    }
    const auto remaining = bytes.size() - offset;
    const auto size = args[2] ? args[2] : remaining;
    if (size > remaining) {
        return invalid_call;
    }
    const auto result = output(memory, args[3], sizeof(std::uint32_t));
    const auto bits = lock_address(size);
    if (!bits) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    }
    const auto destination = memory.write(*bits, size);
    std::ranges::copy(bytes.subspan(offset, size), destination.begin());
    *vacant = ResourceLock{args[0], *bits, size, flags == D3DLOCK_READONLY, offset};
    write32(result, 0, *bits);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::unlock_vertex_buffer(Object& buffer, std::uint32_t address, const X86Memory& memory) {
    const auto locked = lock_index(address);
    if (!locked) {
        return invalid_call;
    }
    auto& lock = resource_locks_[*locked];
    if (!lock->read_only) {
        const auto source = memory.read(lock->address, lock->size);
        std::ranges::copy(source, std::span(buffer.vertex_buffer.bytes).subspan(lock->offset, lock->size).begin());
    }
    lock.reset();
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::set_stream(Object& device, Args args) {
    if (args[1]) {
        return invalid_call;
    }
    if (args[2]) {
        const auto entry = objects_.find(args[2]);
        if (entry == objects_.end() || entry->second.type != Interface::vertex_buffer ||
            entry->second.parent != args[0] || !entry->second.refs) {
            return invalid_call;
        }
        entry->second.bound_standalone = true;
        device.stream0.offset = args[3];
        device.stream0.stride = args[4];
    }
    const auto previous = std::exchange(device.stream0.buffer, args[2]);
    if (previous != args[2]) {
        unbind_attachment(previous);
    }
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::get_stream(Object& device, Args args, const X86Memory& memory) {
    if (args[1] || !args[2] || !args[3] || !args[4]) {
        return invalid_call;
    }
    const auto offset = output(memory, args[3], sizeof(std::uint32_t));
    const auto stride = output(memory, args[4], sizeof(std::uint32_t));
    get_attachment(device, device.stream0.buffer, args[2], memory, S_OK);
    write32(offset, 0, device.stream0.offset);
    write32(stride, 0, device.stream0.stride);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::make_declaration(Args args, const X86Memory& memory) {
    if (!args[1] || !args[2]) {
        return invalid_call;
    }
    constexpr std::uint32_t end_stream = 0xff;
    std::vector<D3DVERTEXELEMENT9> elements;
    do {
        // MAXD3DDECLLENGTH excludes the end marker.
        if (elements.size() > MAXD3DDECLLENGTH) {
            return invalid_call;
        }
        const auto offset = elements.size() * sizeof(D3DVERTEXELEMENT9);
        const auto bytes = memory.read(args[1] + static_cast<std::uint32_t>(offset), sizeof(D3DVERTEXELEMENT9));
        auto& element = elements.emplace_back();
        std::memcpy(&element, bytes.data(), sizeof(element));
        if (element.Stream != end_stream &&
            (element.Stream >= 16 || element.Offset % 4 || element.Type >= D3DDECLTYPE_UNUSED ||
             element.Method > D3DDECLMETHOD_LOOKUPPRESAMPLED || element.Usage > D3DDECLUSAGE_SAMPLE ||
             element.UsageIndex > 15)) {
            return invalid_call;
        }
    } while (elements.back().Stream != end_stream);
    const auto result = output(memory, args[2], sizeof(std::uint32_t));
    const auto address = publish({.type = Interface::vertex_declaration, .parent = args[0],
                                  .elements = std::move(elements)}, memory);
    write32(result, 0, address);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::bind_declaration(Object& device, Args args) {
    if (args[1]) {
        const auto entry = objects_.find(args[1]);
        if (entry == objects_.end() || entry->second.type != Interface::vertex_declaration ||
            entry->second.parent != args[0] || !entry->second.refs) {
            return invalid_call;
        }
        entry->second.bound_standalone = true;
    }
    // A declaration replaces the fixed vertex format.
    device.fvf = 0;
    const auto previous = std::exchange(device.declaration, args[1]);
    if (previous != args[1]) {
        unbind_attachment(previous);
    }
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::read_declaration(const Object& declaration, Args args, const X86Memory& memory) const {
    if (!args[2]) {
        return invalid_call;
    }
    const auto count = output(memory, args[2], sizeof(std::uint32_t));
    if (args[1]) {
        const auto bytes = std::as_bytes(std::span(declaration.elements));
        std::ranges::copy(bytes, output(memory, args[1], bytes.size()).begin());
    }
    write32(count, 0, static_cast<std::uint32_t>(declaration.elements.size()));
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::stretch_rect(std::uint32_t device, bool in_scene, Args args, const X86Memory& memory) {
    const auto source = objects_.find(args[1]);
    const auto destination = objects_.find(args[3]);
    if (source == objects_.end() || destination == objects_.end() || source->second.type != Interface::surface ||
        destination->second.type != Interface::surface || !source->second.refs || !destination->second.refs ||
        !source->second.surface || !destination->second.surface || source->second.parent != device ||
        destination->second.parent != device || presenting_device_ == device || is_locked(args[1]) || is_locked(args[3])) {
        return invalid_call;
    }
    Win32D3d9Filter filter{};
    switch (args[5]) {
    case D3DTEXF_NONE: filter = Win32D3d9Filter::none; break;
    case D3DTEXF_POINT: filter = Win32D3d9Filter::point; break;
    case D3DTEXF_LINEAR: filter = Win32D3d9Filter::linear; break;
    default: return invalid_call;
    }
    const auto& src = source->second.description;
    const auto& dst = destination->second.description;
    if (src.depth_stencil != dst.depth_stencil) {
        return invalid_call;
    }
    const bool copy_only = standalone_copy_format(src.format) || standalone_copy_format(dst.format);
    if (src.format != dst.format && (src.format == D3DFMT_X8R8G8B8 || dst.format == D3DFMT_X8R8G8B8 || copy_only)) {
        return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    }
    if (copy_only && (args[1] == args[3] || args[2] || args[4] || filter != Win32D3d9Filter::none ||
                      src.width != dst.width || src.height != dst.height)) {
        return invalid_call;
    }
    const auto source_rect = read_rect(memory, args[2]);
    const auto destination_rect = read_rect(memory, args[4]);
    const auto src_full = full_rect(src);
    const auto dst_full = full_rect(dst);
    const auto from = source_rect.value_or(src_full);
    const auto to = destination_rect.value_or(dst_full);
    if (!inside(from, src_full) || !inside(to, dst_full)) {
        return invalid_call;
    }
    const bool same_shape = from.right - from.left == to.right - to.left &&
                            from.bottom - from.top == to.bottom - to.top;
    if ((src.depth_stencil &&
        (in_scene || src.discardable || dst.discardable || src.format != dst.format || args[1] == args[3] ||
         !same_shape || from != src_full || to != dst_full || filter != Win32D3d9Filter::none)) ||
        (args[1] == args[3] && !same_shape)) {
        return invalid_call;
    }
    return backend_->stretch_rect(*source->second.surface, *destination->second.surface,
                                  {source_rect, destination_rect, filter});
}

std::optional<std::uint32_t> Win32D3d9::Impl::lock_address(std::size_t size) const noexcept {
    const auto occupied = std::ranges::find_if(resource_locks_, [](const auto& lock) { return lock.has_value(); });
    auto limit = arena_end_;
    // At most one span is occupied when a new lock reaches this point.
    if (occupied != resource_locks_.end() && size > arena_end_ - ((*occupied)->address + (*occupied)->size)) {
        limit = (*occupied)->address;
    }
    return size <= limit - next_ ? std::optional{static_cast<std::uint32_t>(limit - size)} : std::nullopt;
}

std::optional<std::size_t> Win32D3d9::Impl::lock_index(std::uint32_t address) const noexcept {
    for (std::size_t index = 0; index < resource_locks_.size(); ++index) {
        if (resource_locks_[index] && resource_locks_[index]->object == address) {
            return index;
        }
    }
    return {};
}

std::uint32_t Win32D3d9::Impl::capture_backbuffer(const Object& color, std::size_t size, Win32D3d9Frame& frame) {
    const auto status = backend_->capture_frame(*color.surface, frame).value_or(static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE));
    if (status != S_OK) {
        return status;
    }
    const auto& desc = color.description;
    return frame.width == desc.width && frame.height == desc.height && frame.guest_format == desc.format &&
           frame.bgra.size() == size ? S_OK : invalid_call;
}

std::uint32_t Win32D3d9::Impl::lock_backbuffer(const Object& color, Args args, const X86Memory& memory) {
    const auto vacant = std::ranges::find_if(resource_locks_, [](const auto& lock) { return !lock; });
    const auto occupied = std::ranges::find_if(resource_locks_, [](const auto& lock) { return lock.has_value(); });
    if (!color.description.lockable || vacant == resource_locks_.end() || is_locked(args[0]) || args[2] ||
        (args[3] && args[3] != D3DLOCK_READONLY) || presenting_device_ == color.parent ||
        (occupied != resource_locks_.end() && objects_.at((*occupied)->object).parent != color.parent) ||
        objects_.at(color.parent).inside_scene) {
        return invalid_call;
    }
    if (!args[1]) {
        return bad_pointer;
    }
    const auto result = output(memory, args[1], guest_locked_rect_size);
    const auto& desc = color.description;
    const auto size = Win32D3d9Frame::bgra_size(desc.width, desc.height);
    const auto bits = size ? lock_address(*size) : std::nullopt;
    if (!bits) {
        return static_cast<std::uint32_t>(E_OUTOFMEMORY);
    }
    const auto destination = memory.write(*bits, *size);
    Win32D3d9Frame frame;
    const auto status = capture_backbuffer(color, *size, frame);
    if (status != S_OK) {
        return status;
    }
    std::ranges::copy(frame.bgra, destination.begin());
    *vacant = ResourceLock{args[0], *bits, *size, args[3] == D3DLOCK_READONLY};
    write32(result, 0, desc.width * 4);
    write32(result, sizeof(std::uint32_t), *bits);
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::unlock_backbuffer(Object& color, std::uint32_t address, const X86Memory& memory) {
    const auto locked = lock_index(address);
    if (!locked) {
        return invalid_call;
    }
    auto& lock = resource_locks_[*locked];
    if (!lock->read_only) {
        const auto bytes = memory.read(lock->address, lock->size);
        const auto status = backend_->upload_backbuffer(*color.surface, bytes).value_or(
            static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE));
        if (status != S_OK) {
            return status;
        }
    }
    lock.reset();
    return S_OK;
}

std::uint32_t Win32D3d9::Impl::present(Thunk thunk, Args args, const X86Memory& memory) {
    const std::lock_guard delivery_lock(present_mutex_);
    if (delivering_frame_) {
        return invalid_call;
    }
    PresentWork work;
    const auto status = dispatch(thunk, args, memory, &work);
    if (status != S_OK) {
        return status;
    }
    delivering_frame_ = true;
    bool delivered = false;
    try {
        if (!work.refresh_paced) {
            delivered = frame_sink_(std::move(work.frame));
        } else if (const auto reached = await_virtual_refresh()) {
            delivered = frame_sink_(std::move(work.frame));
            if (delivered) {
                update_virtual_refresh(std::max(*reached, headless_fullscreen_->scheduler->elapsed()));
            }
        }
    } catch (const std::bad_alloc&) {
        delivering_frame_ = false;
        finish_present(false);
        throw;
    } catch (...) {
        // A failed consumer cannot acknowledge the guest's frame.
    }
    delivering_frame_ = false;
    finish_present(delivered);
    return delivered ? S_OK : static_cast<std::uint32_t>(D3DERR_DEVICELOST);
}

void Win32D3d9::Impl::update_virtual_refresh(std::chrono::nanoseconds accepted) noexcept {
    if (accepted < std::chrono::nanoseconds::zero() || accepted > std::chrono::nanoseconds::max() - refresh_period_) {
        next_virtual_refresh_.reset();
        return;
    }
    next_virtual_refresh_ = accepted + refresh_period_;
}

std::optional<std::chrono::nanoseconds> Win32D3d9::Impl::await_virtual_refresh() {
    if (!next_virtual_refresh_) {
        return {};
    }
    auto& scheduler = *headless_fullscreen_->scheduler;
    auto current = scheduler.elapsed();
    if (current < std::chrono::nanoseconds::zero()) {
        return {};
    }
    if (current < *next_virtual_refresh_) {
        if (!scheduler.wait_until(*next_virtual_refresh_)) {
            return {};
        }
        current = scheduler.elapsed();
    }
    return current >= *next_virtual_refresh_ ? std::optional{current} : std::nullopt;
}

void Win32D3d9::Impl::finish_present(bool accepted) {
    const std::lock_guard lock(dispatch_mutex_);
    const auto presenting = std::exchange(presenting_device_, std::nullopt);
    if (!accepted || !presenting) {
        return;
    }
    auto& device = objects_.at(*presenting);
    auto& first = objects_.at(device.attachments[0]).surface;
    auto& second = objects_.at(device.attachments[2]).surface;
    auto retired = std::move(first);
    first = std::move(second);
    second = std::move(device.discard_spare);
    device.discard_spare = std::move(retired);
}

std::uint32_t Win32D3d9::Impl::dispatch(Thunk thunk, Args args, const X86Memory& memory, PresentWork* work) {
    const std::lock_guard lock(dispatch_mutex_);
    if (thunk.type == Interface::exports) {
        return (args[0] & 0x7fffffffu) == 32 ? publish({.type = Interface::factory}, memory) : 0;
    }
    const auto entry = objects_.find(args[0]);
    if (entry == objects_.end() || entry->second.type != thunk.type) {
        return thunk.slot == 1 || thunk.slot == 2 ? 0 : invalid_call;
    }
    auto& object = entry->second;
    auto& reference_owner = object.texture_level_view ? objects_.at(object.parent) : object;
    if (!reference_owner.refs) {
        return thunk.slot == 1 || thunk.slot == 2 ? 0 : invalid_call;
    }
    switch (thunk.slot) {
    case 0: return query_interface(args[0], object, args, memory);
    case 1: return add_ref(reference_owner);
    case 2: return release(object.texture_level_view ? object.parent : args[0]);
    default: break;
    }
    if (thunk.type == Interface::factory) {
        if (thunk.slot == adapter_count) {
            return 1;
        }
        if (thunk.slot == adapter_identifier) {
            if (args[1] != D3DADAPTER_DEFAULT || (args[2] != 0 && args[2] != D3DENUM_WHQL_LEVEL) || !args[3]) {
                return invalid_call;
            }
            const auto identifier = output(memory, args[3], guest_adapter_identifier_size);
            std::ranges::fill(identifier, std::byte{});
            constexpr auto description_offset = offsetof(D3DADAPTER_IDENTIFIER9, Description);
            constexpr auto description_capacity = sizeof(D3DADAPTER_IDENTIFIER9::Description);
            const auto description_size = std::min({adapter_.description.size(), adapter_.description.find('\0'),
                                                    description_capacity - 1});
            std::memcpy(identifier.data() + description_offset, adapter_.description.data(), description_size);
            write32(identifier, offsetof(D3DADAPTER_IDENTIFIER9, VendorId), adapter_.vendor_id);
            write32(identifier, offsetof(D3DADAPTER_IDENTIFIER9, DeviceId), adapter_.device_id);
            return S_OK;
        }
        if (thunk.slot == adapter_mode_count) {
            return args[1] == D3DADAPTER_DEFAULT
                ? static_cast<std::uint32_t>(std::ranges::count(display_modes_, args[2], &Win32D3d9DisplayMode::format)) : 0u;
        }
        if (thunk.slot == enum_adapter_modes) {
            if (args[1] != D3DADAPTER_DEFAULT || !args[4]) {
                return invalid_call;
            }
            auto index = args[3];
            for (const auto& mode : display_modes_) {
                if (mode.format != args[2]) {
                    continue;
                }
                if (index == 0) {
                    write_display_mode(output(memory, args[4], sizeof(D3DDISPLAYMODE)), mode);
                    return S_OK;
                }
                --index;
            }
            return invalid_call;
        }
        if (thunk.slot == adapter_display_mode) {
            if (args[1] != D3DADAPTER_DEFAULT || !args[2]) {
                return invalid_call;
            }
            const auto result = output(memory, args[2], sizeof(D3DDISPLAYMODE));
            if (!current_display_mode_) {
                return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
            }
            write_display_mode(result, *current_display_mode_);
            return S_OK;
        }
        if (thunk.slot == check_device_type) {
            if (args[1] != D3DADAPTER_DEFAULT || args[3] == D3DFMT_UNKNOWN) {
                return invalid_call;
            }
            constexpr auto unavailable = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
            switch (args[2]) {
            case D3DDEVTYPE_HAL:
                if (!args[5]) {
                    return args[3] == D3DFMT_X8R8G8B8 && args[4] == D3DFMT_X8R8G8B8 && supports_headless_fullscreen()
                        ? S_OK : unavailable;
                }
                if (!current_display_mode_ || current_display_mode_->format != D3DFMT_X8R8G8B8 ||
                    args[3] != current_display_mode_->format) {
                    return unavailable;
                }
                return args[4] == D3DFMT_A8R8G8B8 ||
                       (args[4] == D3DFMT_X8R8G8B8 && backend_->supports_attachment_pair(args[4], D3DFMT_D24S8)) ||
                       (packed_color_format(args[4]) && frame_sink_ &&
                        (backend_->supports_attachment_pair(args[4], D3DFMT_D16) ||
                         backend_->supports_attachment_pair(args[4], D3DFMT_D24S8) ||
                         backend_->supports_attachment_pair(args[4], D3DFMT_D24X8)))
                    ? S_OK : unavailable;
            case D3DDEVTYPE_REF:
            case D3DDEVTYPE_SW:
            case D3DDEVTYPE_NULLREF:
                return unavailable;
            default:
                return invalid_call;
            }
        }
        if (thunk.slot == check_device_format) {
            constexpr auto roles = D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL;
            const auto usage = args[4];
            const auto resource = args[5];
            const auto format = args[6];
            if (args[1] != D3DADAPTER_DEFAULT || args[3] == D3DFMT_UNKNOWN || format == D3DFMT_UNKNOWN ||
                resource < D3DRTYPE_SURFACE || resource > D3DRTYPE_INDEXBUFFER || (usage & roles) == roles) {
                return invalid_call;
            }
            constexpr auto unavailable = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
            switch (args[2]) {
            case D3DDEVTYPE_HAL: break;
            case D3DDEVTYPE_REF:
            case D3DDEVTYPE_SW:
            case D3DDEVTYPE_NULLREF:
                return unavailable;
            default:
                return invalid_call;
            }
            const bool windowed_display = current_display_mode_ && current_display_mode_->format == D3DFMT_X8R8G8B8 &&
                                          args[3] == current_display_mode_->format;
            const bool virtual_depth = usage == D3DUSAGE_DEPTHSTENCIL && format == D3DFMT_D24S8 &&
                                       args[3] == D3DFMT_X8R8G8B8 && supports_headless_fullscreen();
            if (resource == D3DRTYPE_TEXTURE) {
                return windowed_display && has_texture_backend() && usage == 0 && format == D3DFMT_A8R8G8B8
                    ? S_OK : unavailable;
            }
            if ((!windowed_display && !virtual_depth) || resource != D3DRTYPE_SURFACE ||
                (usage != D3DUSAGE_RENDERTARGET && usage != D3DUSAGE_DEPTHSTENCIL)) {
                return unavailable;
            }
            const bool depth_stencil = usage == D3DUSAGE_DEPTHSTENCIL;
            if (depth_stencil && supports_format(format, false)) {
                return invalid_call;
            }
            return supports_format(format, depth_stencil) && backend_->supports_surface_format(format, depth_stencil)
                ? S_OK : unavailable;
        }
        if (thunk.slot == check_device_multisample) {
            const auto format = args[3];
            if (args[1] != D3DADAPTER_DEFAULT || format == D3DFMT_UNKNOWN || args[5] > D3DMULTISAMPLE_16_SAMPLES) {
                return invalid_call;
            }
            constexpr auto unavailable = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
            switch (args[2]) {
            case D3DDEVTYPE_HAL: break;
            case D3DDEVTYPE_REF:
            case D3DDEVTYPE_SW:
            case D3DDEVTYPE_NULLREF:
                return unavailable;
            default:
                return invalid_call;
            }
            const bool depth_stencil = supports_format(format, true);
            if (args[5] != D3DMULTISAMPLE_NONE || !supports_format(format, depth_stencil)) {
                return unavailable;
            }
            if (!args[4]) {
                if ((format != D3DFMT_X8R8G8B8 && format != D3DFMT_D24S8) || !supports_headless_fullscreen()) {
                    return unavailable;
                }
            } else if (!backend_->supports_surface_format(format, depth_stencil) &&
                !(format == D3DFMT_X8R8G8B8 && current_display_mode_ &&
                  current_display_mode_->format == D3DFMT_X8R8G8B8 &&
                  backend_->supports_attachment_pair(format, D3DFMT_D24S8))) {
                return unavailable;
            }
            if (args[6]) {
                write32(output(memory, args[6], sizeof(std::uint32_t)), 0, 1);
            }
            return S_OK;
        }
        if (thunk.slot == check_depth_stencil_match) {
            if (args[1] != D3DADAPTER_DEFAULT || args[3] == D3DFMT_UNKNOWN ||
                !supports_format(args[4], false) || !supports_format(args[5], true)) {
                return invalid_call;
            }
            switch (args[2]) {
            case D3DDEVTYPE_HAL:
                if (current_display_mode_ && current_display_mode_->format == D3DFMT_X8R8G8B8 &&
                    args[3] == current_display_mode_->format && args[4] == D3DFMT_A8 &&
                    supports_explicit_clear_depth(args[5])) {
                    return S_OK;
                }
                if (args[3] == D3DFMT_X8R8G8B8 && args[4] == D3DFMT_X8R8G8B8 && args[5] == D3DFMT_D24S8 &&
                    supports_headless_fullscreen()) {
                    return S_OK;
                }
                if (current_display_mode_ && current_display_mode_->format == D3DFMT_X8R8G8B8 &&
                    args[3] == current_display_mode_->format &&
                    (!packed_color_format(args[4]) || frame_sink_) &&
                    supports_windowed_pair(args[4], args[5]) && backend_->supports_attachment_pair(args[4], args[5])) {
                    return S_OK;
                }
                [[fallthrough]];
            case D3DDEVTYPE_REF:
            case D3DDEVTYPE_SW:
            case D3DDEVTYPE_NULLREF:
                return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
            default:
                return invalid_call;
            }
        }
        if (thunk.slot == factory_caps) {
            return args[1] == D3DADAPTER_DEFAULT ? write_device_caps(args[2], args[3], memory) : invalid_call;
        }
        return thunk.slot == create_device ? make_device(args, memory) : invalid_call;
    }
    if (thunk.type == Interface::device) {
        switch (thunk.slot) {
        case test_cooperative_level:
            return object.fullscreen_window && !accepts_fullscreen_window(object.fullscreen_window)
                ? static_cast<std::uint32_t>(D3DERR_DEVICELOST) : S_OK;
        // Managed textures keep a system copy, and the backend owns their video memory.
        case evict_managed: return S_OK;
        case get_factory: return get_parent(object, args[1], memory);
        case set_gamma_ramp:
        case get_gamma_ramp: return gamma_ramp(object, args, thunk.slot == set_gamma_ramp, memory);
        case set_transform:
        case get_transform: return transform(object, args, thunk.slot == set_transform, memory);
        case set_viewport:
        case get_viewport: return viewport(object, args[1], thunk.slot == set_viewport, memory);
        case device_caps: return write_device_caps(D3DDEVTYPE_HAL, args[1], memory);
        case create_texture_slot: return create_texture(args, memory);
        case create_vertex_buffer: return make_vertex_buffer(args, memory);
        case set_stream_source: return set_stream(object, args);
        case get_stream_source: return get_stream(object, args, memory);
        case set_texture_slot: return set_texture(object, args);
        case get_texture_slot:
            return args[1] < texture_stage_count()
                ? get_attachment(object, object.texture_stages[args[1]].texture, args[2], memory, S_OK)
                : invalid_call;
        case set_texture_stage_state_slot:
            if (args[1] < texture_stage_count()) {
                return set_stage_op(object.texture_stages[args[1]], args[2], args[3], args[1] == 1,
                                    dual_texture_backend_ != nullptr);
            }
            // Accept an explicit terminator after the last supported stage.
            return dual_texture_backend_ && args[1] == 2 && args[3] == D3DTOP_DISABLE &&
                           (args[2] == D3DTSS_COLOROP || args[2] == D3DTSS_ALPHAOP)
                ? S_OK : invalid_call;
        case set_sampler_state_slot:
            return args[1] < texture_stage_count()
                ? set_stage_sampler(object.texture_stages[args[1]], args[2], args[3], dual_texture_backend_ != nullptr)
                : invalid_call;
        case get_texture_stage_state_slot:
        case get_sampler_state_slot: {
            if (args[1] >= texture_stage_count() || !args[3]) {
                return invalid_call;
            }
            const auto value = thunk.slot == get_texture_stage_state_slot
                ? texture_stage_register(args[2]) : sampler_register(object.texture_stages[args[1]], args[2]);
            if (!value) {
                return invalid_call;
            }
            write32(output(memory, args[3], sizeof(std::uint32_t)), 0, *value);
            return S_OK;
        }
        case create_target: return create_surface(args[0], false, args, memory);
        case create_depth: return create_surface(args[0], true, args, memory);
        case get_back_buffer: {
            if (args[1] || args[3] != D3DBACKBUFFER_TYPE_MONO) {
                return invalid_call;
            }
            const bool two_backbuffers = static_cast<bool>(object.discard_spare);
            if (args[2] > static_cast<std::uint32_t>(two_backbuffers)) {
                if (two_backbuffers) {
                    write32(output(memory, args[4], sizeof(std::uint32_t)), 0, 0);
                }
                return invalid_call;
            }
            return get_attachment(object, object.attachments[args[2] ? 2 : 0], args[4], memory);
        }
        case get_target: return args[1] == 0 ? get_attachment(object, object.current[0], args[2], memory) : invalid_call;
        case get_depth: return get_attachment(object, object.current[1], args[1], memory);
        case set_render_target: return args[1] == 0 ? set_attachment(object, 0, args[2], args[0]) : invalid_call;
        case set_depth_stencil: return set_attachment(object, 1, args[1], args[0]);
        case clear_attachments: return clear_explicit_pair(object, args);
        // The bridge has no index buffer objects, so the binding always stays unbound.
        case set_indices: return args[1] ? invalid_call : S_OK;
        case get_indices:
            if (!args[1]) {
                return invalid_call;
            }
            write32(output(memory, args[1], sizeof(std::uint32_t)), 0, 0);
            return S_OK;
        case set_fvf:
            if (!supports_fvf(args[1])) {
                return invalid_call;
            }
            object.fvf = args[1];
            unbind_attachment(std::exchange(object.declaration, 0u));
            return S_OK;
        case get_fvf:
            if (!args[1]) {
                return invalid_call;
            }
            write32(output(memory, args[1], sizeof(std::uint32_t)), 0, object.fvf);
            return S_OK;
        case create_declaration: return make_declaration(args, memory);
        case set_declaration: return bind_declaration(object, args);
        case get_declaration:
            return args[1] ? get_attachment(object, object.declaration, args[1], memory, S_OK) : invalid_call;
        // GetDeviceCaps reports shader version zero, so a device refuses every program and keeps null bindings.
        case create_vertex_shader:
        case create_pixel_shader:
            if (args[2]) {
                write32(output(memory, args[2], sizeof(std::uint32_t)), 0, 0);
            }
            return invalid_call;
        case set_vertex_shader:
        case set_pixel_shader: return args[1] ? invalid_call : S_OK;
        case get_vertex_shader:
        case get_pixel_shader:
            if (!args[1]) {
                return invalid_call;
            }
            write32(output(memory, args[1], sizeof(std::uint32_t)), 0, 0);
            return S_OK;
        case set_render_state:
        case get_render_state: {
            const auto& registers = PretransformedRenderState::registers;
            const auto descriptor = std::ranges::find(registers, args[1], &PretransformedRenderState::Register::selector);
            if (descriptor == registers.end()) {
                return thunk.slot == set_render_state ? set_draw_state(object.draw_state, args[1], args[2]) : invalid_call;
            }
            auto& value = object.pretransformed_state.values[static_cast<std::size_t>(descriptor - registers.begin())];
            if (thunk.slot == set_render_state) {
                if (args[2] != descriptor->initial && args[2] != descriptor->alternate) {
                    return invalid_call;
                }
                value = args[2];
            } else {
                if (!args[2]) {
                    return invalid_call;
                }
                write32(output(memory, args[2], sizeof(std::uint32_t)), 0, value);
            }
            return S_OK;
        }
        case draw_primitive: return draw_stream(object, args);
        case draw_primitive_up: return draw_up(object, args, memory);
        case stretch: return stretch_rect(args[0], object.inside_scene, args, memory);
        case present_frame: {
            if (!work || object.inside_scene || !object.attachments[0] || is_locked(object.attachments[0]) ||
                is_locked(object.attachments[2]) || args[1] || args[2] || args[3] || args[4] ||
                (object.fullscreen_window && !accepts_fullscreen_window(object.fullscreen_window))) {
                return invalid_call;
            }
            const auto& attachment = objects_.at(object.attachments[0]);
            const auto& desc = attachment.description;
            const auto size = Win32D3d9Frame::bgra_size(desc.width, desc.height);
            if (!size) {
                return static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
            }
            const auto status = capture_backbuffer(attachment, *size, work->frame);
            if (status == S_OK && object.gamma_ramp) {
                apply_gamma_ramp(*object.gamma_ramp, work->frame.bgra);
            }
            if (status == S_OK && object.discard_spare) {
                presenting_device_ = args[0];
                work->refresh_paced = object.refresh_paced;
            }
            return status;
        }
        case begin_scene:
        case end_scene: {
            const bool entering = thunk.slot == begin_scene;
            if (object.inside_scene == entering) {
                return invalid_call;
            }
            object.inside_scene = entering;
            return S_OK;
        }
        default: return invalid_call;
        }
    }
    if (thunk.slot == get_device) {
        return get_parent(object, args[1], memory);
    }
    if (thunk.type == Interface::vertex_declaration) {
        return thunk.slot == declaration_get ? read_declaration(object, args, memory) : invalid_call;
    }
    if (thunk.type == Interface::vertex_buffer) {
        const auto& buffer = object.vertex_buffer;
        switch (thunk.slot) {
        case get_type: return D3DRTYPE_VERTEXBUFFER;
        case vertex_buffer_lock: return lock_vertex_buffer(object, args, memory);
        case vertex_buffer_unlock: return unlock_vertex_buffer(object, args[0], memory);
        case vertex_buffer_description: {
            const std::array description{
                static_cast<std::uint32_t>(D3DFMT_VERTEXDATA), static_cast<std::uint32_t>(D3DRTYPE_VERTEXBUFFER),
                buffer.usage, buffer.pool, static_cast<std::uint32_t>(buffer.bytes.size()), buffer.fvf,
            };
            const auto result = output(memory, args[1], sizeof(description));
            std::memcpy(result.data(), description.data(), sizeof(description));
            return S_OK;
        }
        default: return invalid_call;
        }
    }
    if (thunk.type == Interface::texture) {
        switch (thunk.slot) {
        case get_type: return D3DRTYPE_TEXTURE;
        case texture_get_level_count: return 1;
        case texture_get_surface_level: return get_texture_level(object, args, memory);
        case texture_lock_rect:
            return args[1] ? invalid_call : lock_texture(object, args[0], args[2], args[3], args[4], memory);
        case texture_unlock_rect: return args[1] ? invalid_call : unlock_texture(object, args[0], memory);
        case texture_get_level_desc:
            return args[1] ? invalid_call : write_surface_desc(object.description, true, args[2], memory);
        default: return invalid_call;
        }
    }
    if (object.texture_level_view) {
        switch (thunk.slot) {
        case get_type: return D3DRTYPE_SURFACE;
        case get_container: return query_interface(object.parent, reference_owner, args, memory);
        case get_desc: return write_surface_desc(object.description, true, args[1], memory);
        case lock_rect: return lock_texture(reference_owner, object.parent, args[1], args[2], args[3], memory);
        case unlock_rect:
            return is_locked(object.parent) ? unlock_texture(reference_owner, object.parent, memory) : S_OK;
        default: return invalid_call;
        }
    }
    switch (thunk.slot) {
    case get_type: return D3DRTYPE_SURFACE;
    case get_desc: return write_surface_desc(object.description, false, args[1], memory);
    case lock_rect: return lock_backbuffer(object, args, memory);
    case unlock_rect: return unlock_backbuffer(object, args[0], memory);
    default: return invalid_call;
    }
}

Win32D3d9::Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend)
    : Win32D3d9(arena_address, arena_size, std::move(backend), {}) {}

Win32D3d9::Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
                     Win32D3d9AdapterIdentity adapter)
    : Win32D3d9(arena_address, arena_size, std::move(backend), std::move(adapter), {}) {}

Win32D3d9::Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
                     Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes)
    : Win32D3d9(arena_address, arena_size, std::move(backend), std::move(adapter), std::move(display_modes), std::nullopt) {}

Win32D3d9::Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
                     Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
                     std::optional<Win32D3d9DisplayMode> current_display_mode)
    : Win32D3d9(arena_address, arena_size, std::move(backend), std::move(adapter), std::move(display_modes),
                current_display_mode, {}) {}

Win32D3d9::Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
                     Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
                     std::optional<Win32D3d9DisplayMode> current_display_mode, Win32D3d9FrameSink frame_sink)
    : Win32D3d9(arena_address, arena_size, std::move(backend), std::move(adapter), std::move(display_modes),
                current_display_mode, std::move(frame_sink), std::nullopt) {}

Win32D3d9::Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
                     Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
                     std::optional<Win32D3d9DisplayMode> current_display_mode, Win32D3d9FrameSink frame_sink,
                     std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen)
    : impl_(std::make_unique<Impl>(arena_address, arena_size, std::move(backend), std::move(adapter),
                                  std::move(display_modes), current_display_mode, std::move(frame_sink),
                                  std::move(headless_fullscreen))) {}

Win32D3d9::Win32D3d9(std::shared_ptr<Win32D3d9Engine> engine) : engine_(std::move(engine)) {
    if (!engine_) {
        throw std::invalid_argument("The full D3D9 bridge requires an engine");
    }
}

Win32D3d9::~Win32D3d9() = default;

bool Win32D3d9::headless_fullscreen_mode_fits(Win32D3d9DisplayMode mode, std::uint32_t arena_size) noexcept {
    const auto bytes = Win32D3d9Frame::bgra_size(mode.width, mode.height);
    return mode.format == D3DFMT_X8R8G8B8 && mode.refresh_rate && bytes &&
           *bytes * 2 + dual_backbuffer_arena_overhead <= arena_size;
}

std::span<const Pe32ImportThunk> Win32D3d9::imports() noexcept { return imports_table; }
std::span<const std::uint32_t> Win32D3d9::thunk_pages() noexcept { return thunk_pages_table; }

std::optional<Win32ThunkDescription> Win32D3d9::describe(std::uint32_t address) noexcept {
    const auto thunk = decode(address);
    if (!thunk) {
        return std::nullopt;
    }
    const auto* entry = method(*thunk);
    const auto name = entry ? Pe32ImportSymbol{entry->name} : Pe32ImportSymbol{static_cast<std::uint16_t>(thunk->slot)};
    return Win32ThunkDescription{module, name, interface_names[static_cast<std::size_t>(thunk->type)]};
}

std::span<const std::uint32_t> Win32D3d9::full_thunk_pages() noexcept { return full_thunk_pages_table; }

std::optional<Win32ThunkDescription> Win32D3d9::describe_full(std::uint32_t address) noexcept {
    const auto thunk = d3d9::decode_guest_token(address);
    if (!thunk) {
        return std::nullopt;
    }
    return Win32ThunkDescription{module, Pe32ImportSymbol{d3d9::guest_method(*thunk).name},
                                 d3d9::guest_interface_name(thunk->type)};
}

std::optional<Win32ThunkDescription> Win32D3d9::describe_thunk(std::uint32_t address) const noexcept {
    return engine_ ? describe_full(address) : describe(address);
}

namespace {

// The engine's view of the guest.
struct EngineMemory final : d3d9::GuestMemory {
    explicit EngineMemory(const X86Memory& regions) : memory(regions) {}
    [[nodiscard]] std::span<const std::byte> read(std::uint32_t address, std::size_t size) const override {
        return memory.read(address, size);
    }
    [[nodiscard]] std::span<std::byte> write(std::uint32_t address, std::size_t size) const override {
        return memory.write(address, size);
    }

    const X86Memory& memory;
};

} // namespace

bool Win32D3d9::invoke(X86ThreadState& thread, const X86Memory& memory) {
    if (engine_) {
        const auto target = d3d9::decode_guest_token(thread.eip);
        if (!target || d3d9::guest_method(*target).returns_float) {
            return false;
        }
        const auto& selected = d3d9::guest_method(*target);
        const auto preserved = thread.eax;
        x86_abi::stdcall(thread, memory, selected.args, [&](Args args) {
            const auto result = engine_->call(static_cast<std::uint32_t>(target->type), target->slot, args, EngineMemory(memory));
            return selected.returns_value ? result : preserved;
        });
        return true;
    }
    const auto thunk = decode(thread.eip);
    const auto* entry = thunk
        ? method(*thunk, impl_->has_frame_sink(), impl_->has_draw_backend(), impl_->has_explicit_clear_backend(),
                 impl_->texture_stage_count()) : nullptr;
    if (!entry) {
        return false;
    }
    const auto caller_eax = thread.eax;
    x86_abi::stdcall(thread, memory, entry->args, [&](Args args) -> std::uint32_t {
        try {
            if (entry == &present_method) {
                return impl_->present(*thunk, args, memory);
            }
            return impl_->dispatch(*thunk, args, memory);
        } catch (const X86MemoryFault&) {
            if (thunk->type == Interface::factory &&
                (thunk->slot == adapter_identifier || thunk->slot == enum_adapter_modes || thunk->slot == adapter_display_mode ||
                 thunk->slot == check_device_multisample)) {
                return invalid_call;
            }
            return thunk->type == Interface::exports ? 0 : bad_pointer;
        } catch (const std::bad_alloc&) {
            return thunk->type == Interface::exports ? 0 : static_cast<std::uint32_t>(E_OUTOFMEMORY);
        } catch (const std::invalid_argument&) {
            return thunk->type == Interface::exports ? 0 : invalid_call;
        }
    });
    if (!entry->returns_value) {
        thread.eax = caller_eax;
    }
    return true;
}

} // namespace pirates
