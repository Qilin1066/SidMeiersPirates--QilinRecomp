#pragma once

#include "vulkan_resource_cache.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace pirates::smoke {

struct GraphicsPipelineState {
    vk::PipelineColorBlendAttachmentState blend{
        .srcColorBlendFactor = vk::BlendFactor::eOne, .srcAlphaBlendFactor = vk::BlendFactor::eOne,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    bool depth_test{};
    bool depth_write{};
    vk::CompareOp depth_compare{vk::CompareOp::eAlways};
    bool stencil_test{};
    vk::StencilOpState front{};
    vk::StencilOpState back{};
    vk::CullModeFlags cull{};
    vk::FrontFace front_face{vk::FrontFace::eCounterClockwise};
    bool depth_bias{};
    float depth_bias_constant{};
    float depth_bias_slope{};
    float depth_bias_clamp{};

    bool operator==(const GraphicsPipelineState&) const = default;
};

struct GraphicsPipelineFamily {
    vk::PipelineLayout layout;
    vk::RenderPass render_pass;
    std::uint32_t subpass{};
    vk::PrimitiveTopology topology{vk::PrimitiveTopology::eTriangleList};
    vk::SampleCountFlagBits samples{vk::SampleCountFlagBits::e1};
    std::span<const vk::VertexInputBindingDescription> bindings;
    std::span<const vk::VertexInputAttributeDescription> attributes;
};

// One render thread owns a family using main VS/FS entry points and one color attachment.
// The device, pipeline layout, and render pass must remain valid while the family creates pipelines.
// The device and pipeline layout must outlive all leases and their GPU uses.
// Viewport, scissor, stencil reference, and blend constants are set dynamically when drawing.
// The caller enables any optional device features used by its state, such as depth-bias clamp.
class GraphicsPipelineCache {
public:
    using Lease = std::shared_ptr<const vk::raii::Pipeline>;

    GraphicsPipelineCache(const vk::raii::Device& device, vk::raii::ShaderModule vertex, vk::raii::ShaderModule fragment,
                          const GraphicsPipelineFamily& family, std::size_t capacity = 32,
                          std::span<const std::uint8_t> seed = {});

    // Retain this lease until every command buffer and submission using it has retired.
    [[nodiscard]] Lease acquire(const GraphicsPipelineState& state);
    // Only seed another family with data compatible with its Vulkan device and driver.
    [[nodiscard]] std::vector<std::uint8_t> driver_data() const;

private:
    struct StateHash {
        std::size_t operator()(const GraphicsPipelineState& state) const noexcept;
    };

    [[nodiscard]] vk::raii::Pipeline create_pipeline(const GraphicsPipelineState& state) const;

    const vk::raii::Device& device_;
    VulkanResourceCache<GraphicsPipelineState, Lease, StateHash> entries_;
    vk::raii::ShaderModule vertex_;
    vk::raii::ShaderModule fragment_;
    vk::raii::PipelineCache driver_cache_;
    std::vector<vk::VertexInputBindingDescription> bindings_;
    std::vector<vk::VertexInputAttributeDescription> attributes_;
    vk::PipelineLayout layout_;
    vk::RenderPass render_pass_;
    std::uint32_t subpass_;
    vk::PrimitiveTopology topology_;
    vk::SampleCountFlagBits samples_;
};

} // namespace pirates::smoke
