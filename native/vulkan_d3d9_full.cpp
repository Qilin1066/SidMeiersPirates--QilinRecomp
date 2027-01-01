#include "vulkan_d3d9_full.hpp"

#include "d3d9_bridge.hpp"
#include "d3d9_vulkan_renderer.hpp"
#include "vulkan_smoke.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace pirates::smoke {
namespace {

struct FullD3d9Device {
    FullD3d9Device(std::shared_ptr<VulkanValidationLog> log, std::function<void(std::string_view)> report)
        : validation(log ? std::move(log) : std::make_shared<VulkanValidationLog>()),
          instance(loader.create_instance({}, nullptr, validation.get())), messenger(validation->watch(instance)) {
        auto adapters = instance.enumeratePhysicalDevices();
        for (auto& candidate : adapters) {
            const auto queue = find_graphics_queue(candidate);
            if (queue && d3d9::supports_vulkan_renderer(candidate)) {
                physical = std::move(candidate);
                auto selected = d3d9::create_vulkan_renderer_device(physical, queue->queue_family);
                device = std::move(selected.device);
                renderer = d3d9::make_vulkan_renderer(physical, device, queue->queue_family,
                                                      {.features = selected.features, .report = std::move(report)});
                return;
            }
        }
        throw std::runtime_error("No Vulkan 1.3 graphics device supports the D3D9 renderer");
    }

    VulkanLoader loader;
    std::shared_ptr<VulkanValidationLog> validation;
    vk::raii::Instance instance;
    vk::raii::DebugUtilsMessengerEXT messenger;
    vk::raii::PhysicalDevice physical{nullptr};
    vk::raii::Device device{nullptr};
    std::unique_ptr<d3d9::Renderer> renderer;
};

} // namespace

std::shared_ptr<Win32D3d9> make_vulkan_d3d9_full(std::uint32_t arena_address, std::uint32_t arena_size,
                                                std::shared_ptr<VulkanValidationLog> validation,
                                                Win32D3d9HeadlessFullscreen fullscreen, Win32D3d9FrameSink frame_sink,
                                                std::function<void(std::string_view)> report) {
    auto owner = std::make_shared<FullD3d9Device>(std::move(validation), report);
    const auto properties = owner->physical.getProperties();
    const auto name_end = std::ranges::find(properties.deviceName, '\0');
    auto window_is_live = std::move(fullscreen.guest_window_is_live);
    if (!window_is_live && fullscreen.guest_window) {
        window_is_live = [window = fullscreen.guest_window](std::uint32_t candidate) { return candidate == window; };
    }
    d3d9::GuestConfig config{
        .adapter = {.description = {properties.deviceName.begin(), name_end}, .vendor_id = properties.vendorID,
                    .device_id = properties.deviceID},
        .display_modes = {fullscreen.mode},
        .current_mode = fullscreen.mode,
        .frame_sink = std::move(frame_sink),
        .scheduler = std::move(fullscreen.scheduler),
        .window_is_live = std::move(window_is_live),
        .report = std::move(report),
    };
    auto* const renderer = owner->renderer.get();
    return d3d9::make_guest_d3d9(arena_address, arena_size, std::shared_ptr<d3d9::Renderer>(std::move(owner), renderer),
                                 std::move(config));
}

} // namespace pirates::smoke
