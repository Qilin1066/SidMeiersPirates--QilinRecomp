#pragma once

#include "vulkan_smoke.hpp"

namespace pirates::smoke {

#if defined(VK_USE_PLATFORM_WIN32_KHR)
struct NativeWindow {
    HINSTANCE instance{};
    HWND window{};
};
#elif defined(VK_USE_PLATFORM_WAYLAND_KHR)
struct NativeWindow {
    wl_display* display{};
    wl_surface* surface{};
};
#elif defined(VK_USE_PLATFORM_METAL_EXT)
struct NativeWindow {
    const CAMetalLayer* layer{};
};
#endif

// Headless callers can use VulkanLoader::create_instance without WSI extensions.
[[nodiscard]] std::span<const char* const> native_surface_extensions() noexcept;
[[nodiscard]] vk::raii::Instance create_window_instance(
    const VulkanLoader& loader, std::span<const char* const> extra_extensions = {},
    bool* debug_utils_enabled = nullptr, VulkanValidationLog* validation = nullptr);

// The host owns these handles and keeps them alive until the Vulkan surface is destroyed.
[[nodiscard]] vk::raii::SurfaceKHR create_window_surface(const vk::raii::Instance& instance, NativeWindow window);

} // namespace pirates::smoke
