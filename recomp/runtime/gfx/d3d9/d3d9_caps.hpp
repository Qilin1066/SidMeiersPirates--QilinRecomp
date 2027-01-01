#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

// Capabilities of the full D3D9 path. They state only what d3d9_renderer.hpp and d3d9_programs.hpp can express.
namespace pirates::d3d9 {

inline constexpr std::size_t device_caps_size = 304;

// Writes a complete D3DCAPS9 for the HAL device of adapter zero. The layout has no pointers.
void write_device_caps(std::span<std::byte, device_caps_size> destination) noexcept;

// IDirect3D9::CheckDeviceFormat for a HAL device. Returns D3D_OK, D3DOK_NOAUTOGEN, D3DERR_NOTAVAILABLE or
// D3DERR_INVALIDCALL. The renderer's supports_image remains the authority for the running Vulkan device.
[[nodiscard]] std::uint32_t check_format(std::uint32_t adapter_format, std::uint32_t usage,
                                         std::uint32_t resource_type, std::uint32_t format) noexcept;

} // namespace pirates::d3d9
