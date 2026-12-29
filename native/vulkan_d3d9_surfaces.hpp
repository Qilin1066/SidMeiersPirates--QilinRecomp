#pragma once

#include "vulkan_surface_store.hpp"
#include "win32_d3d9.hpp"

#include <functional>

namespace pirates::smoke {

struct VulkanD3d9Blit {
    VulkanSurfaceLease source;
    VulkanSurfaceLease destination;
    vk::ImageLayout source_layout;
    vk::ImageLayout destination_layout;
    VulkanSurfaceBlit work;
};

// Surface-only backend. No device/swapchain is created here. The scheduler
// supplies command recording and queue dependencies, returns the guest HRESULT,
// and retains the blit through GPU completion if it submits work.
// Keep the physical and logical Vulkan devices alive through pending work.
class VulkanD3d9Surfaces final : public Win32D3d9Backend {
public:
    using Schedule = std::function<std::uint32_t(VulkanD3d9Blit)>;

    VulkanD3d9Surfaces(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                       Schedule schedule);
    VulkanD3d9Surfaces(const VulkanD3d9Surfaces&) = delete;
    VulkanD3d9Surfaces& operator=(const VulkanD3d9Surfaces&) = delete;

    std::unique_ptr<Win32D3d9Surface> create_surface(const Win32D3d9SurfaceDesc& description) override;
    std::uint32_t stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                               const Win32D3d9StretchRect& request) override;

private:
    std::shared_ptr<VulkanSurfaceStore> store_;
    Schedule schedule_;
};

} // namespace pirates::smoke
