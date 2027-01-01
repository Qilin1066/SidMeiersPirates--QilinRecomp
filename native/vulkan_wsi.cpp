#include "vulkan_wsi.hpp"

#include <array>
#include <stdexcept>
#include <vector>

namespace pirates::smoke {

std::span<const char* const> native_surface_extensions() noexcept {
#if defined(VK_USE_PLATFORM_WIN32_KHR)
    static constexpr std::array extensions{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
#elif defined(VK_USE_PLATFORM_WAYLAND_KHR)
    static constexpr std::array extensions{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    static constexpr std::array extensions{VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
#endif
    return extensions;
}

vk::raii::Instance create_window_instance(const VulkanLoader& loader,
                                          std::span<const char* const> extra_extensions,
                                          bool* debug_utils_enabled, VulkanValidationLog* validation) {
    const auto required = native_surface_extensions();
    std::vector<const char*> extensions(required.begin(), required.end());
    extensions.insert(extensions.end(), extra_extensions.begin(), extra_extensions.end());
#if defined(VK_USE_PLATFORM_METAL_EXT) && !defined(VK_USE_PLATFORM_WIN32_KHR) && !defined(VK_USE_PLATFORM_WAYLAND_KHR)
    constexpr std::array portability{VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME};
    if (loader.supports_extensions(portability)) {
        extensions.push_back(portability.front());
    }
#endif
    return loader.create_instance(extensions, debug_utils_enabled, validation);
}

vk::raii::SurfaceKHR create_window_surface(const vk::raii::Instance& instance, NativeWindow window) {
#if defined(VK_USE_PLATFORM_WIN32_KHR)
    if (!window.instance || !window.window) {
        throw std::invalid_argument("Win32 Vulkan surface requires an instance and window handle");
    }
    if (!*instance || !instance.getDispatcher()->vkCreateWin32SurfaceKHR) {
        throw std::invalid_argument("Win32 Vulkan surface requires VK_KHR_win32_surface");
    }
    return instance.createWin32SurfaceKHR(vk::Win32SurfaceCreateInfoKHR{
        .hinstance = window.instance,
        .hwnd = window.window,
    });
#elif defined(VK_USE_PLATFORM_WAYLAND_KHR)
    if (!window.display || !window.surface) {
        throw std::invalid_argument("Wayland Vulkan surface requires a display and surface handle");
    }
    if (!*instance || !instance.getDispatcher()->vkCreateWaylandSurfaceKHR) {
        throw std::invalid_argument("Wayland Vulkan surface requires VK_KHR_wayland_surface");
    }
    return instance.createWaylandSurfaceKHR(vk::WaylandSurfaceCreateInfoKHR{
        .display = window.display,
        .surface = window.surface,
    });
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    if (!window.layer) {
        throw std::invalid_argument("Metal Vulkan surface requires a CAMetalLayer");
    }
    if (!*instance || !instance.getDispatcher()->vkCreateMetalSurfaceEXT) {
        throw std::invalid_argument("Metal Vulkan surface requires VK_EXT_metal_surface");
    }
    return instance.createMetalSurfaceEXT(vk::MetalSurfaceCreateInfoEXT{.pLayer = window.layer});
#endif
}

} // namespace pirates::smoke
