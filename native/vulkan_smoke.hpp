#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <optional>
#include <span>

namespace pirates::smoke {

struct GraphicsAdapter {
    vk::PhysicalDeviceProperties properties;
    std::uint32_t queue_family;
};

std::optional<GraphicsAdapter> find_graphics_queue(const vk::raii::PhysicalDevice& device,
                                                   vk::SurfaceKHR surface = {});
vk::raii::Instance create_instance(const vk::raii::Context& context,
                                   std::span<const char* const> extensions = {});
vk::raii::Device create_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                               std::span<const char* const> extensions = {});

#ifdef _WIN32
void run_presentation(const vk::raii::Context& context);
#endif

} // namespace pirates::smoke
