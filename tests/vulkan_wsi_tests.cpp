#include "vulkan_wsi.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string_view>

int main() {
    using namespace pirates::smoke;

    const auto extensions = native_surface_extensions();
#ifdef VK_USE_PLATFORM_WIN32_KHR
    constexpr std::string_view platform_extension = "VK_KHR_win32_surface";
#else
    constexpr std::string_view platform_extension = "VK_KHR_wayland_surface";
#endif
    const auto includes = [extensions](std::string_view expected) {
        return std::ranges::any_of(extensions, [expected](const char* name) { return name == expected; });
    };
    if (extensions.size() != 2 || !includes("VK_KHR_surface") || !includes(platform_extension)) {
        std::fputs("Unexpected Vulkan window extension list\n", stderr);
        return 1;
    }
    try {
        (void)create_window_surface(vk::raii::Instance{nullptr}, NativeWindow{});
    } catch (const std::invalid_argument&) {
        return 0;
    }
    std::fputs("Vulkan surface creation accepted missing handles\n", stderr);
    return 1;
}
