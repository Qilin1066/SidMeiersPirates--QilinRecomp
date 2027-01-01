#pragma once

#include "vulkan_d3d9_surfaces.hpp"

namespace pirates::smoke {

// The full D3D9 front end over a headless Vulkan 1.3 device. Like make_vulkan_d3d9_headless_fullscreen, it exposes
// exactly the configured virtual mode. The report names each refused guest request and renderer operation.
[[nodiscard]] std::shared_ptr<Win32D3d9> make_vulkan_d3d9_full(
    std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<VulkanValidationLog> validation,
    Win32D3d9HeadlessFullscreen fullscreen, Win32D3d9FrameSink frame_sink,
    std::function<void(std::string_view)> report);

} // namespace pirates::smoke
