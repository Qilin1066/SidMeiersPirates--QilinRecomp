#pragma once

#include "vulkan_debug.hpp"

namespace pirates::smoke {

struct DisplayOverlayImage {
    vk::Image image;
    vk::ImageView view;
};

// Blends a premultiplied, linear RGBA8 overlay over a premultiplied RGBA8 scene in
// place. Both non-aliased eR8G8B8A8Unorm storage views cover one mip and layer of equal native size.
// Keep this object and its views alive until the recorded GPU work has completed.
class VulkanDisplayOverlay {
public:
    VulkanDisplayOverlay(const vk::raii::Device& device, DisplayOverlayImage scene, DisplayOverlayImage overlay,
                         vk::Extent2D extent, const DebugUtils& debug = DebugUtils{});

    // Record outside a render pass on a compute-capable queue. The caller transitions
    // both storage images to GENERAL and synchronizes the scene's read and write and
    // the overlay's read, including any consecutive composite of the same scene.
    void record(const vk::raii::CommandBuffer& command) const;

private:
    vk::Extent2D extent_;
    vk::raii::DescriptorSetLayout bindings_{nullptr};
    vk::raii::DescriptorPool pool_{nullptr};
    vk::raii::DescriptorSet set_{nullptr};
    vk::raii::PipelineLayout layout_{nullptr};
    vk::raii::Pipeline pipeline_{nullptr};
};

} // namespace pirates::smoke
