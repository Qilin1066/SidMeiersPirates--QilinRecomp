#pragma once

#include "vulkan_debug.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace pirates::smoke {

struct GraphicsAdapter {
    vk::PhysicalDeviceProperties properties;
    std::uint32_t queue_family;
};

// Keep the loader alive until all instances and their children are destroyed.
class VulkanLoader {
public:
    VulkanLoader();

    [[nodiscard]] bool supports_extensions(std::span<const char* const> extensions) const;
    [[nodiscard]] vk::raii::Instance create_instance(std::span<const char* const> extensions = {},
                                                    bool* debug_utils_enabled = nullptr,
                                                    VulkanValidationLog* validation = nullptr) const;

private:
    [[nodiscard]] bool supports_extension(const char* name) const;

    vk::raii::Context context_;
    std::vector<vk::ExtensionProperties> extensions_;
};

std::optional<GraphicsAdapter> find_graphics_queue(const vk::raii::PhysicalDevice& device,
                                                   vk::SurfaceKHR surface = {});
vk::raii::Device create_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                               std::span<const char* const> extensions = {});

struct Maintenance5Device {
    vk::raii::Device device;
    bool maintenance5_enabled;
};

// The returned flag describes the features actually enabled on the logical device.
[[nodiscard]] Maintenance5Device create_device_with_optional_maintenance5(const vk::raii::PhysicalDevice& physical,
                                                                          std::uint32_t family);

// SPIR-V must have passed validation for the selected Vulkan environment.
vk::raii::ShaderModule create_shader_module(const vk::raii::Device& device,
                                           std::span<const std::uint32_t> validated_spirv,
                                           const DebugUtils& debug = DebugUtils{},
                                           std::string_view label = {});

} // namespace pirates::smoke
