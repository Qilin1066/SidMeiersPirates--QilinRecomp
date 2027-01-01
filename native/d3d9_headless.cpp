#include "d3d9_headless.hpp"

#include <stdexcept>
#include <utility>

namespace pirates::d3d9 {
namespace {

struct HeadlessDevice {
    explicit HeadlessDevice(std::shared_ptr<smoke::VulkanValidationLog> log)
        : validation(log ? std::move(log) : std::make_shared<smoke::VulkanValidationLog>()),
          instance(loader.create_instance({}, nullptr, validation.get())), messenger(validation->watch(instance)) {
        auto adapters = instance.enumeratePhysicalDevices();
        for (auto& candidate : adapters) {
            const auto queue = smoke::find_graphics_queue(candidate);
            if (queue && supports_vulkan_renderer(candidate)) {
                physical = std::move(candidate);
                family = queue->queue_family;
                auto selected = create_vulkan_renderer_device(physical, family);
                device = std::move(selected.device);
                features = selected.features;
                return;
            }
        }
        throw std::runtime_error("No Vulkan 1.3 graphics device supports the D3D9 renderer");
    }

    smoke::VulkanLoader loader;
    std::shared_ptr<smoke::VulkanValidationLog> validation;
    vk::raii::Instance instance;
    vk::raii::DebugUtilsMessengerEXT messenger;
    vk::raii::PhysicalDevice physical{nullptr};
    vk::raii::Device device{nullptr};
    std::uint32_t family{};
    VulkanRendererFeatures features;
};

} // namespace

std::unique_ptr<Renderer> make_headless_vulkan_renderer(std::shared_ptr<smoke::VulkanValidationLog> validation,
                                                        std::function<void(std::string_view)> report) {
    auto owner = std::make_shared<HeadlessDevice>(std::move(validation));
    const auto& host = *owner;
    return make_vulkan_renderer(std::move(owner), host.physical, host.device, host.family,
                                {.features = host.features, .report = std::move(report)});
}

} // namespace pirates::d3d9
