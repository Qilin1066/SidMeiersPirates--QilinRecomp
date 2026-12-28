#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <stdexcept>

namespace pirates::smoke {

struct ColorBlitRect {
    vk::Offset2D begin;
    vk::Offset2D end;
};

namespace color_blit_detail {

struct Axis {
    std::int32_t source;
    std::int32_t destination;
    std::uint64_t source_length;
    std::uint64_t destination_length;
    std::uint64_t begin;
    std::uint64_t end;
};

inline Axis intersect_axis(std::int32_t source_begin, std::int32_t source_end, std::uint32_t source_limit,
                           std::int32_t dest_begin, std::int32_t dest_end, std::uint32_t dest_limit) {
    if (source_begin > source_end || dest_begin > dest_end) {
        throw std::invalid_argument("Vulkan color blit requires ordered rectangle endpoints");
    }
    const auto source_first = std::clamp<std::int64_t>(source_begin, 0, source_limit);
    const auto source_last = std::clamp<std::int64_t>(source_end, 0, source_limit);
    const auto dest_first = std::clamp<std::int64_t>(dest_begin, 0, dest_limit);
    const auto dest_last = std::clamp<std::int64_t>(dest_end, 0, dest_limit);
    if (source_first == source_last || dest_first == dest_last) {
        return {};
    }
    const auto source_length = static_cast<std::uint64_t>(std::int64_t{source_end} - source_begin);
    const auto dest_length = static_cast<std::uint64_t>(std::int64_t{dest_end} - dest_begin);
    // Both images constrain the same affine interval. Use its common denominator
    // source_length * dest_length, which fits in uint64_t for signed 32-bit endpoints.
    const auto source_low = static_cast<std::uint64_t>(source_first - source_begin) * dest_length;
    const auto source_high = static_cast<std::uint64_t>(source_last - source_begin) * dest_length;
    const auto dest_low = static_cast<std::uint64_t>(dest_first - dest_begin) * source_length;
    const auto dest_high = static_cast<std::uint64_t>(dest_last - dest_begin) * source_length;
    return {source_begin, dest_begin, source_length, dest_length,
            std::max(source_low, dest_low), std::min(source_high, dest_high)};
}

inline std::int32_t endpoint(std::int32_t origin, std::uint64_t position, std::uint64_t divisor) {
    if (position % divisor != 0) {
        throw std::invalid_argument("Clipped color blit would require a fractional Vulkan image offset");
    }
    return static_cast<std::int32_t>(origin + static_cast<std::int64_t>(position / divisor));
}

} // namespace color_blit_detail

// Clip forward rectangles to mip level zero, array layer zero of two 2D color images.
// Empty intersections return no region. Fractional clipped endpoints require
// a different implementation to preserve the original scale and sampling phase.
[[nodiscard]] inline std::optional<vk::ImageBlit2> clip_color_blit(
    ColorBlitRect source, vk::Extent2D source_extent, ColorBlitRect destination, vk::Extent2D destination_extent) {
    using color_blit_detail::endpoint;
    using color_blit_detail::intersect_axis;
    const auto x = intersect_axis(source.begin.x, source.end.x, source_extent.width,
                                  destination.begin.x, destination.end.x, destination_extent.width);
    const auto y = intersect_axis(source.begin.y, source.end.y, source_extent.height,
                                  destination.begin.y, destination.end.y, destination_extent.height);
    if (x.begin >= x.end || y.begin >= y.end) {
        return std::nullopt;
    }
    constexpr vk::ImageSubresourceLayers layer{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1};
    return vk::ImageBlit2{
        .srcSubresource = layer,
        .srcOffsets = std::array{
            vk::Offset3D{endpoint(x.source, x.begin, x.destination_length),
                         endpoint(y.source, y.begin, y.destination_length), 0},
            vk::Offset3D{endpoint(x.source, x.end, x.destination_length),
                         endpoint(y.source, y.end, y.destination_length), 1},
        },
        .dstSubresource = layer,
        .dstOffsets = std::array{
            vk::Offset3D{endpoint(x.destination, x.begin, x.source_length),
                         endpoint(y.destination, y.begin, y.source_length), 0},
            vk::Offset3D{endpoint(x.destination, x.end, x.source_length),
                         endpoint(y.destination, y.end, y.source_length), 1},
        },
    };
}

// The caller prepares compatible images, transfer layouts and synchronization.
[[nodiscard]] inline bool record_clipped_color_blit(
    const vk::raii::CommandBuffer& command, vk::Image source, ColorBlitRect source_rect, vk::Extent2D source_extent,
    vk::Image destination, ColorBlitRect destination_rect, vk::Extent2D destination_extent, vk::Filter filter) {
    const auto region = clip_color_blit(source_rect, source_extent, destination_rect, destination_extent);
    if (!region) {
        return false;
    }
    command.blitImage2(vk::BlitImageInfo2{
        .srcImage = source, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = destination, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = 1, .pRegions = &*region, .filter = filter,
    });
    return true;
}

} // namespace pirates::smoke
