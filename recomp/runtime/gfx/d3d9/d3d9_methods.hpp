#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

// The complete IDirect3D9 vtables, and the guest token scheme the diagnostic fills them with. The first seven
// interfaces share the tokens of the strict bridge.
namespace pirates::d3d9 {

inline constexpr std::uint32_t guest_token_base = 0xf2800000;
inline constexpr std::uint32_t guest_interface_stride = 0x1000;
inline constexpr std::uint32_t guest_slot_stride = 16;

enum class GuestInterface : std::uint32_t {
    exports, factory, device, surface, texture, vertex_buffer, vertex_declaration,
    index_buffer, cube_texture, volume_texture, volume, query, state_block, vertex_shader, pixel_shader, swap_chain,
};
inline constexpr std::size_t guest_interfaces = 16;

struct GuestMethod {
    std::string_view name;
    std::uint32_t slot{};
    std::uint8_t args{}; // Stack words, including the object pointer.
    bool returns_value{true};
    bool returns_float{}; // Returned in ST(0): the engine gives its bits.
};
struct GuestThunk {
    GuestInterface type;
    std::uint32_t slot;
};

[[nodiscard]] constexpr std::uint32_t guest_token(GuestInterface type, std::uint32_t slot) noexcept {
    return guest_token_base + static_cast<std::uint32_t>(type) * guest_interface_stride + slot * guest_slot_stride;
}
[[nodiscard]] std::string_view guest_interface_name(GuestInterface type) noexcept;
[[nodiscard]] std::uint32_t guest_slot_count(GuestInterface type) noexcept;
[[nodiscard]] std::optional<GuestThunk> decode_guest_token(std::uint32_t address) noexcept;
[[nodiscard]] const GuestMethod& guest_method(GuestThunk thunk) noexcept;

} // namespace pirates::d3d9
