#pragma once

#include "vulkan_fsr3.hpp"

#include <vulkan/vulkan_raii.hpp>

namespace pirates::smoke {

struct Fsr3SourceEnabledFeatures {
    bool storage_read_without_format{};
    bool storage_write_without_format{};
};

// Source-built FSR 3.1.6, using the FP32 Vulkan shader bundle. Scene input is
// linear LDR with forward depth, render-resolution motion and separate jitter.
class VulkanFsr3Source {
public:
    VulkanFsr3Source(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                     Fsr3SourceEnabledFeatures enabled, vk::Extent2D render_size, vk::Extent2D display_size);
    ~VulkanFsr3Source();
    VulkanFsr3Source(const VulkanFsr3Source&) = delete;
    VulkanFsr3Source& operator=(const VulkanFsr3Source&) = delete;

    // Inputs are shader-read-only and output is GENERAL on entry and exit.
    // Submit on a compute-capable queue in recorded order. Keep the resources
    // alive until GPU completion and wait before destroying the context.
    void record(const vk::raii::CommandBuffer& command, const Fsr3Frame& frame);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates::smoke
