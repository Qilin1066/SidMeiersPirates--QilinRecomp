#pragma once

#include "vulkan_stretch_rect.hpp"

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace pirates::smoke {

enum class VulkanSurfaceId : std::uint64_t {};

struct VulkanSurfaceDesc {
    vk::Format format;
    vk::Extent2D extent;
    vk::ImageUsageFlags usage;
    bool discardable{};
    bool maintenance5_enabled{};
};

class VulkanSurface {
public:
    [[nodiscard]] vk::Image image() const noexcept { return *image_; }
    // Transfer-only surfaces have no view.
    [[nodiscard]] vk::ImageView view() const noexcept { return *view_; }
    [[nodiscard]] vk::ImageSubresourceRange range() const noexcept { return range_; }
    [[nodiscard]] const StretchRectSurface& description() const noexcept { return description_; }

private:
    friend class VulkanSurfaceStore;
    VulkanSurface(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                  const VulkanSurfaceDesc& desc);

    StretchRectSurface description_;
    vk::ImageSubresourceRange range_;
    vk::raii::DeviceMemory memory_{nullptr};
    vk::raii::Image image_{nullptr};
    vk::raii::ImageView view_{nullptr};
};

using VulkanSurfaceLease = std::shared_ptr<const VulkanSurface>;

class VulkanSurfaceBlit {
public:
    VulkanSurfaceBlit(VulkanSurfaceBlit&&) noexcept = default;
    VulkanSurfaceBlit& operator=(VulkanSurfaceBlit&&) = delete;

    [[nodiscard]] vk::PipelineStageFlags2 source_stages() const noexcept;
    [[nodiscard]] vk::PipelineStageFlags2 destination_stage() const noexcept;
    // Single recording, outside rendering. Callers prepare the source in
    // TRANSFER_SRC_OPTIMAL and the distinct destination in TRANSFER_DST_OPTIMAL.
    // Layouts are restored to these states. Callers own queue dependencies and
    // keep this work alive until its commands finish or are discarded.
    [[nodiscard]] bool record(const vk::raii::CommandBuffer& command);

private:
    friend class VulkanSurfaceStore;
    VulkanSurfaceBlit(VulkanSurfaceLease source, VulkanSurfaceLease destination, StretchRectPlan plan);

    VulkanSurfaceLease source_;
    VulkanSurfaceLease destination_;
    StretchRectPlan plan_;
    VulkanSurfaceLease scratch_;
    VulkanSurfaceLease padded_source_;
    VulkanSurfaceLease snapshot_;
    bool recorded_{};
};

// Owns single-sample, one-mip, one-layer surfaces. Device and dispatch must
// outlive the store, leases and prepared work. Serialize calls on this store.
class VulkanSurfaceStore {
public:
    VulkanSurfaceStore(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device);
    VulkanSurfaceStore(const VulkanSurfaceStore&) = delete;
    VulkanSurfaceStore& operator=(const VulkanSurfaceStore&) = delete;

    [[nodiscard]] bool supports(const VulkanSurfaceDesc& desc) const;
    [[nodiscard]] VulkanSurfaceId create(const VulkanSurfaceDesc& desc);
    [[nodiscard]] VulkanSurfaceLease acquire(VulkanSurfaceId id) const;
    // Invalidates the ID immediately. In-flight work retains its own leases.
    [[nodiscard]] bool release(VulkanSurfaceId id);
    // Aliasing is determined by the IDs. Unsupported plans fail before recording.
    [[nodiscard]] VulkanSurfaceBlit prepare_stretch_rect(VulkanSurfaceId source, VulkanSurfaceId destination,
                                                         StretchRectRequest request = {}) const;

private:
    [[nodiscard]] VulkanSurfaceLease allocate(const VulkanSurfaceDesc& desc) const;

    const vk::raii::PhysicalDevice& physical_;
    const vk::raii::Device& device_;
    vk::Extent2D image_limit_;
    std::unordered_map<VulkanSurfaceId, VulkanSurfaceLease> surfaces_;
};

} // namespace pirates::smoke
