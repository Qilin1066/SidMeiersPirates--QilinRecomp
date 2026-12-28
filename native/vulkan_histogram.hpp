#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <span>

namespace pirates::smoke {

// Record the histogram into color attachment zero inside an active render pass.
void draw_frame_histogram(const vk::raii::CommandBuffer& command, vk::Extent2D extent,
                          std::span<const std::uint32_t> bins);

} // namespace pirates::smoke
