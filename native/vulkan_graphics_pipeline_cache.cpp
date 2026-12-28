#include "vulkan_graphics_pipeline_cache.hpp"

#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace pirates::smoke {
namespace {

void normalize_blend_factors(vk::BlendOp op, vk::BlendFactor& source, vk::BlendFactor& destination) {
    if (op == vk::BlendOp::eMin || op == vk::BlendOp::eMax) {
        source = vk::BlendFactor::eOne;
        destination = vk::BlendFactor::eZero;
    }
}

GraphicsPipelineState normalize(GraphicsPipelineState state) {
    if (state.blend.blendEnable && state.blend.colorWriteMask) {
        state.blend.blendEnable = VK_TRUE;
        normalize_blend_factors(state.blend.colorBlendOp, state.blend.srcColorBlendFactor, state.blend.dstColorBlendFactor);
        normalize_blend_factors(state.blend.alphaBlendOp, state.blend.srcAlphaBlendFactor, state.blend.dstAlphaBlendFactor);
    } else {
        const auto color_write = state.blend.colorWriteMask;
        state.blend = GraphicsPipelineState{}.blend;
        state.blend.colorWriteMask = color_write;
    }
    if (!state.depth_test) {
        state.depth_write = false;
        state.depth_compare = vk::CompareOp::eAlways;
    }
    if (!state.stencil_test) {
        state.front = vk::StencilOpState{};
        state.back = vk::StencilOpState{};
    }
    state.front.reference = 0;
    state.back.reference = 0;
    if (!state.depth_bias) {
        state.depth_bias_constant = 0;
        state.depth_bias_slope = 0;
        state.depth_bias_clamp = 0;
    } else if (!std::isfinite(state.depth_bias_constant) || !std::isfinite(state.depth_bias_slope) ||
               !std::isfinite(state.depth_bias_clamp)) {
        throw std::invalid_argument("Vulkan pipeline depth bias must be finite");
    }
    return state;
}

std::size_t hash_stencil(const vk::StencilOpState& state) noexcept {
    return hash_vulkan_state(state.failOp, state.passOp, state.depthFailOp, state.compareOp,
                             state.compareMask, state.writeMask, state.reference);
}

} // namespace

GraphicsPipelineCache::GraphicsPipelineCache(const vk::raii::Device& device, vk::raii::ShaderModule vertex,
                                             vk::raii::ShaderModule fragment, const GraphicsPipelineFamily& family,
                                             std::size_t capacity, std::span<const std::uint8_t> seed)
    : device_(device), entries_(capacity), vertex_(std::move(vertex)), fragment_(std::move(fragment)),
      driver_cache_(device.createPipelineCache(vk::PipelineCacheCreateInfo{
          .initialDataSize = seed.size(), .pInitialData = seed.data(),
      })),
      bindings_(family.bindings.begin(), family.bindings.end()),
      attributes_(family.attributes.begin(), family.attributes.end()),
      layout_(family.layout), render_pass_(family.render_pass), subpass_(family.subpass),
      topology_(family.topology), samples_(family.samples) {}

std::vector<std::uint8_t> GraphicsPipelineCache::driver_data() const { return driver_cache_.getData(); }

std::size_t GraphicsPipelineCache::StateHash::operator()(const GraphicsPipelineState& state) const noexcept {
    const auto& blend = state.blend;
    return hash_vulkan_state(blend.blendEnable, blend.srcColorBlendFactor, blend.dstColorBlendFactor,
                             blend.colorBlendOp, blend.srcAlphaBlendFactor, blend.dstAlphaBlendFactor,
                             blend.alphaBlendOp, static_cast<VkColorComponentFlags>(blend.colorWriteMask),
                             state.depth_test, state.depth_write, state.depth_compare, state.stencil_test,
                             hash_stencil(state.front), hash_stencil(state.back), static_cast<VkCullModeFlags>(state.cull),
                             state.front_face, state.depth_bias, state.depth_bias_constant, state.depth_bias_slope,
                             state.depth_bias_clamp);
}

GraphicsPipelineCache::Lease GraphicsPipelineCache::acquire(const GraphicsPipelineState& state) {
    const auto key = normalize(state);
    return entries_.acquire(key, [&] { return std::make_shared<vk::raii::Pipeline>(create_pipeline(key)); });
}

vk::raii::Pipeline GraphicsPipelineCache::create_pipeline(const GraphicsPipelineState& state) const {
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = *vertex_, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = *fragment_, .pName = "main"},
    };
    const vk::PipelineVertexInputStateCreateInfo inputs{
        .vertexBindingDescriptionCount = static_cast<std::uint32_t>(bindings_.size()),
        .pVertexBindingDescriptions = bindings_.data(),
        .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes_.size()),
        .pVertexAttributeDescriptions = attributes_.data(),
    };
    const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = topology_};
    const vk::PipelineViewportStateCreateInfo bounds{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{
        .polygonMode = vk::PolygonMode::eFill, .cullMode = state.cull, .frontFace = state.front_face,
        .depthBiasEnable = state.depth_bias, .depthBiasConstantFactor = state.depth_bias_constant,
        .depthBiasClamp = state.depth_bias_clamp, .depthBiasSlopeFactor = state.depth_bias_slope, .lineWidth = 1,
    };
    const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = samples_};
    const vk::PipelineDepthStencilStateCreateInfo depth_stencil{
        .depthTestEnable = state.depth_test, .depthWriteEnable = state.depth_write, .depthCompareOp = state.depth_compare,
        .stencilTestEnable = state.stencil_test, .front = state.front, .back = state.back,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &state.blend};
    constexpr std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor,
                                       vk::DynamicState::eStencilReference, vk::DynamicState::eBlendConstants};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size()), .pDynamicStates = dynamic_states.data(),
    };
    return device_.createGraphicsPipeline(driver_cache_, vk::GraphicsPipelineCreateInfo{
        .stageCount = static_cast<std::uint32_t>(stages.size()), .pStages = stages.data(),
        .pVertexInputState = &inputs, .pInputAssemblyState = &assembly, .pViewportState = &bounds,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pDepthStencilState = &depth_stencil,
        .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = layout_, .renderPass = render_pass_,
        .subpass = subpass_,
    });
}

} // namespace pirates::smoke
