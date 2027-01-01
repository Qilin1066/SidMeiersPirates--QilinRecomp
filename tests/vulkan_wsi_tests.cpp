#include "vulkan_portability.hpp"
#include "vulkan_wsi.hpp"
#include "vulkan_wsi_progress.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace {

bool portability_extensions_are_selected() {
    using namespace pirates::smoke::detail;
    constexpr char subset[] = "VK_KHR_portability_subset";
    constexpr char named_subset[] = "VK_KHR_portability_subset";
    constexpr char swapchain[] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    constexpr char named_swapchain[] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const char* const requested[] = {swapchain, named_swapchain};
    const char* const explicit_subset[] = {swapchain, subset, named_subset};
    constexpr const char* opt_in[] = {VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME};
    vk::ExtensionProperties subset_property{};
    std::ranges::copy(subset, subset_property.extensionName.begin());
    const std::span advertised{&subset_property, 1};

    const auto native = device_extensions(requested, {});
    const auto portable = device_extensions(requested, advertised);
    const auto explicit_portable = device_extensions(explicit_subset, advertised);
    return portability_instance_flags({}) == vk::InstanceCreateFlags{} &&
           portability_instance_flags(opt_in) == vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR &&
           native.size() == 1 && native[0] == swapchain &&
           portable.size() == 2 && portable[0] == swapchain && std::string_view(portable[1]) == subset &&
           explicit_portable.size() == 2 && explicit_portable[0] == swapchain && explicit_portable[1] == subset;
}

bool rejects_surface(pirates::smoke::NativeWindow window, std::string_view reason = {}) {
    try {
        (void)pirates::smoke::create_window_surface(vk::raii::Instance{nullptr}, window);
    } catch (const std::invalid_argument& error) {
        return std::string_view(error.what()).contains(reason);
    }
    return false;
}

bool reports_swapchain_progress() {
    using namespace pirates::smoke::detail;
    WsiProgress progress;
    if (progress.acquire(VK_SUCCESS) != WsiAcquire::ready ||
        progress.acquire(VK_NOT_READY) != WsiAcquire::retry ||
        progress.acquire(VK_TIMEOUT) != WsiAcquire::retry ||
        progress.acquire(VK_TIMEOUT) != WsiAcquire::retry ||
        progress.acquire(VK_ERROR_OUT_OF_DATE_KHR) != WsiAcquire::rebuild ||
        progress.acquire(VK_SUBOPTIMAL_KHR) != WsiAcquire::ready ||
        progress.acquire(VK_ERROR_DEVICE_LOST) != WsiAcquire::failed) {
        return false;
    }
    progress.rebuild_retries = 2;
    progress.slot_busy = 3;
    progress.present(VK_SUCCESS);
    progress.present(VK_ERROR_OUT_OF_DATE_KHR);
    progress.present(VK_SUBOPTIMAL_KHR);
    progress.present(VK_SUBOPTIMAL_KHR);
    const WsiFrameContext frame{3, 7, 8, 12, 2, 3, 0x7, 0x3, 1, false, true, 1, std::nullopt};
    const auto row = progress.describe(frame);
    return row == "WSI generation=3 active_revision=7 requested_revision=8 submitted_frames=12 next_slot=2 slots=3 "
                  "used_slots=0x7 submitted_slots=0x3 retired_chains=1 present_fences=false stale=true slot=1 image=none "
                  "rebuild_retries=2 slot_busy=3 acquire_not_ready=1 acquire_timeout=2 acquire_out_of_date=1 "
                  "acquire_suboptimal=1 present_out_of_date=1 present_suboptimal=2";
}

} // namespace

int main() {
    using namespace pirates::smoke;

    if (!portability_extensions_are_selected()) {
        std::fputs("Unexpected Vulkan portability extension selection\n", stderr);
        return 1;
    }
    if (!reports_swapchain_progress()) {
        std::fputs("Unexpected Vulkan swapchain recovery context\n", stderr);
        return 1;
    }

    const auto extensions = native_surface_extensions();
#ifdef VK_USE_PLATFORM_WIN32_KHR
    constexpr std::string_view platform_extension = "VK_KHR_win32_surface";
#elif defined(VK_USE_PLATFORM_WAYLAND_KHR)
    constexpr std::string_view platform_extension = "VK_KHR_wayland_surface";
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    constexpr std::string_view platform_extension = "VK_EXT_metal_surface";
    // A borrowed handle must not reach the Vulkan entry point with an invalid instance.
    const char layer{};
    if (!rejects_surface({}, "CAMetalLayer") || !rejects_surface({.layer = &layer}, platform_extension)) {
        std::fputs("Metal surface creation did not distinguish layer and instance validation\n", stderr);
        return 1;
    }
#endif
    const auto includes = [extensions](std::string_view expected) {
        return std::ranges::any_of(extensions, [expected](const char* name) { return name == expected; });
    };
    if (extensions.size() != 2 || !includes("VK_KHR_surface") || !includes(platform_extension)) {
        std::fputs("Unexpected Vulkan window extension list\n", stderr);
        return 1;
    }
    if (!rejects_surface({})) {
        std::fputs("Vulkan surface creation accepted missing handles\n", stderr);
        return 1;
    }
    return 0;
}
