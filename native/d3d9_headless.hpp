#pragma once

#include "d3d9_vulkan_renderer.hpp"
#include "vulkan_smoke.hpp"

namespace pirates::d3d9 {

// Owns an instance and device without any surface. Images keep them alive.
[[nodiscard]] std::unique_ptr<Renderer> make_headless_vulkan_renderer(
    std::shared_ptr<smoke::VulkanValidationLog> validation = {},
    std::function<void(std::string_view)> report = {});

} // namespace pirates::d3d9
