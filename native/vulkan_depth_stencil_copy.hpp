#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <array>
#include <cstdint>
#include <stdexcept>

namespace pirates::smoke {

struct DepthStencilCopySurface {
    vk::Image image;
    vk::Format format;
    vk::Extent2D extent;
    vk::SampleCountFlagBits samples{vk::SampleCountFlagBits::e1};
};

[[nodiscard]] inline vk::ImageAspectFlags depth_stencil_aspects(vk::Format format) noexcept {
    using Aspect = vk::ImageAspectFlagBits;
    switch (format) {
    case vk::Format::eD16Unorm:
    case vk::Format::eX8D24UnormPack32:
    case vk::Format::eD32Sfloat:
        return Aspect::eDepth;
    case vk::Format::eS8Uint:
        return Aspect::eStencil;
    case vk::Format::eD16UnormS8Uint:
    case vk::Format::eD24UnormS8Uint:
    case vk::Format::eD32SfloatS8Uint:
        return Aspect::eDepth | Aspect::eStencil;
    default:
        return {};
    }
}

// Record a full depth/stencil surface copy outside a render pass.
// Callers prepare mip zero and layer zero of two non-discardable, non-aliasing
// 2D images in transfer layouts and synchronize their writes and later uses.
inline void record_depth_stencil_copy(const vk::raii::CommandBuffer& command, const DepthStencilCopySurface& source,
                                       const DepthStencilCopySurface& destination) {
    const auto aspects = depth_stencil_aspects(source.format);
    if (!source.image || !destination.image || source.image == destination.image ||
        !aspects || source.format != destination.format || source.extent != destination.extent ||
        !source.extent.width || !source.extent.height || source.samples != vk::SampleCountFlagBits::e1 ||
        destination.samples != vk::SampleCountFlagBits::e1) {
        throw std::invalid_argument("Depth/stencil copy requires separate, same-format and same-size single-sample images");
    }
    std::array<vk::ImageCopy2, 2> regions{};
    std::uint32_t count = 0;
    for (const auto aspect : {vk::ImageAspectFlagBits::eDepth, vk::ImageAspectFlagBits::eStencil}) {
        if (aspects & aspect) {
            const vk::ImageSubresourceLayers layer{.aspectMask = aspect, .layerCount = 1};
            regions[count++] = vk::ImageCopy2{
                .srcSubresource = layer, .dstSubresource = layer,
                .extent = {source.extent.width, source.extent.height, 1},
            };
        }
    }
    command.copyImage2(vk::CopyImageInfo2{
        .srcImage = source.image, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = destination.image, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = count, .pRegions = regions.data(),
    });
}

} // namespace pirates::smoke
