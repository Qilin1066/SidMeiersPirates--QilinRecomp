#pragma once

#include <vulkan/vulkan.h>

#include <filesystem>
#include <memory>

namespace pirates::smoke {

struct Fsr3Image {
    VkImage image{};
    VkImageCreateInfo create_info{};
};

struct Fsr3Frame {
    Fsr3Image color, depth, motion, output;
    // Jitter and unjittered current-to-previous motion are in render pixels.
    float jitter_x{}, jitter_y{}, delta_ms{16.67f}, near_plane{0.1f}, far_plane{100.f}, vertical_fov{1.f};
    bool reset{};
};

// Optional Windows Vulkan adapter. One context retains history at a fixed render and output size.
// The AMD SDK's Vulkan shaders require computeDerivativeGroupLinear
// (VK_KHR_compute_shader_derivatives) and shaderStorageImageWriteWithoutFormat.
class VulkanFsr3 {
public:
    VulkanFsr3(const std::filesystem::path& loader_dll, VkPhysicalDevice, VkDevice,
               PFN_vkGetDeviceProcAddr, VkExtent2D render_size, VkExtent2D display_size);
    ~VulkanFsr3();
    VulkanFsr3(const VulkanFsr3&) = delete;
    VulkanFsr3& operator=(const VulkanFsr3&) = delete;

    // Inputs are shader-read-only and output is GENERAL on entry and exit.
    // The caller owns transitions, queue ordering, and completion before destroying the context.
    void record(VkCommandBuffer, const Fsr3Frame&);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::smoke
