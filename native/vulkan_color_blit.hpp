#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <variant>

namespace pirates::smoke {

struct ColorBlitRect {
    vk::Offset2D begin;
    vk::Offset2D end;
};

struct ColorBlitScratchPlan {
    vk::Extent2D extent;
    vk::ImageBlit2 blit;
    vk::ImageCopy2 copy;
};

using ColorBlitPlan = std::variant<std::monostate, vk::ImageBlit2, ColorBlitScratchPlan>;

namespace color_blit_detail {

class FractionalOffset : public std::invalid_argument {
public:
    FractionalOffset() : std::invalid_argument("Clipped color blit would require a fractional Vulkan image offset") {}
};

struct DirectedRange {
    std::int32_t origin;
    std::uint64_t length;
    bool reversed;
};

struct Axis {
    DirectedRange source;
    DirectedRange destination;
    std::uint64_t begin;
    std::uint64_t end;
};

inline std::uint64_t distance(std::int64_t first, std::int64_t second) {
    return static_cast<std::uint64_t>(std::max(first, second) - std::min(first, second));
}

inline Axis intersect_axis(std::int32_t source_begin, std::int32_t source_end, std::uint32_t source_limit,
                           std::int32_t dest_begin, std::int32_t dest_end, std::uint32_t dest_limit) {
    const auto source_first = std::clamp<std::int64_t>(source_begin, 0, source_limit);
    const auto source_last = std::clamp<std::int64_t>(source_end, 0, source_limit);
    const auto dest_first = std::clamp<std::int64_t>(dest_begin, 0, dest_limit);
    const auto dest_last = std::clamp<std::int64_t>(dest_end, 0, dest_limit);
    if (source_first == source_last || dest_first == dest_last) {
        return {};
    }
    const DirectedRange source{source_begin, distance(source_begin, source_end), source_end < source_begin};
    const DirectedRange destination{dest_begin, distance(dest_begin, dest_end), dest_end < dest_begin};
    // Both images constrain the same affine interval. Use its common denominator
    // source.length * destination.length, which fits in uint64_t for signed 32-bit endpoints.
    // Distances are measured from each first endpoint, so either direction has increasing parameters.
    const auto source_low = distance(source_begin, source_first) * destination.length;
    const auto source_high = distance(source_begin, source_last) * destination.length;
    const auto dest_low = distance(dest_begin, dest_first) * source.length;
    const auto dest_high = distance(dest_begin, dest_last) * source.length;
    return {source, destination,
            std::max(source_low, dest_low), std::min(source_high, dest_high)};
}

inline std::int32_t endpoint(DirectedRange range, std::uint64_t position, std::uint64_t divisor) {
    if (position % divisor != 0) {
        throw FractionalOffset{};
    }
    const auto offset = static_cast<std::int64_t>(position / divisor);
    return static_cast<std::int32_t>(range.origin + (range.reversed ? -offset : offset));
}

inline void record_blit(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination,
                        const vk::ImageBlit2& region, vk::Filter filter) {
    command.blitImage2(vk::BlitImageInfo2{
        .srcImage = source, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = destination, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = 1, .pRegions = &region, .filter = filter,
    });
}

} // namespace color_blit_detail

// Clip rectangles to mip level zero, array layer zero of two 2D color images.
// Reversed axes preserve their direction in the clipped region.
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
            vk::Offset3D{endpoint(x.source, x.begin, x.destination.length),
                         endpoint(y.source, y.begin, y.destination.length), 0},
            vk::Offset3D{endpoint(x.source, x.end, x.destination.length),
                         endpoint(y.source, y.end, y.destination.length), 1},
        },
        .dstSubresource = layer,
        .dstOffsets = std::array{
            vk::Offset3D{endpoint(x.destination, x.begin, x.source.length),
                         endpoint(y.destination, y.begin, y.source.length), 0},
            vk::Offset3D{endpoint(x.destination, x.end, x.source.length),
                         endpoint(y.destination, y.end, y.source.length), 1},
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
    color_blit_detail::record_blit(command, source, destination, *region, filter);
    return true;
}

// Fractional destination clipping with an in-bounds source uses a full-size
// scratch blit to preserve the original sampling transform, then crops by copying.
[[nodiscard]] inline ColorBlitPlan plan_color_blit(
    ColorBlitRect source, vk::Extent2D source_extent, ColorBlitRect destination, vk::Extent2D destination_extent,
    vk::Extent2D scratch_limit) {
    try {
        if (const auto direct = clip_color_blit(source, source_extent, destination, destination_extent)) {
            return *direct;
        }
        return std::monostate{};
    } catch (const color_blit_detail::FractionalOffset&) {
        const auto inside = [source_extent](vk::Offset2D point) {
            return point.x >= 0 && point.y >= 0 && static_cast<std::uint32_t>(point.x) <= source_extent.width &&
                   static_cast<std::uint32_t>(point.y) <= source_extent.height;
        };
        if (!inside(source.begin) || !inside(source.end)) {
            throw std::invalid_argument("Fractional blit with an out-of-bounds source requires source padding");
        }
    }
    const auto width = color_blit_detail::distance(destination.begin.x, destination.end.x);
    const auto height = color_blit_detail::distance(destination.begin.y, destination.end.y);
    constexpr auto offset_max = static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
    if (width > scratch_limit.width || height > scratch_limit.height || width > offset_max || height > offset_max) {
        throw std::length_error("Fractional color blit scratch image exceeds its extent limit");
    }
    const vk::Extent2D scratch_extent{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)};
    const auto left = std::min(destination.begin.x, destination.end.x);
    const auto top = std::min(destination.begin.y, destination.end.y);
    const auto to_scratch = [left, top](vk::Offset2D point) {
        return vk::Offset2D{
            static_cast<std::int32_t>(std::int64_t{point.x} - left),
            static_cast<std::int32_t>(std::int64_t{point.y} - top),
        };
    };
    const auto region = clip_color_blit(source, source_extent,
                                        {to_scratch(destination.begin), to_scratch(destination.end)},
                                        scratch_extent).value();
    const vk::Offset2D visible_begin{std::max(left, 0), std::max(top, 0)};
    const auto visible_end_x = std::min<std::int64_t>(std::max(destination.begin.x, destination.end.x),
                                                     destination_extent.width);
    const auto visible_end_y = std::min<std::int64_t>(std::max(destination.begin.y, destination.end.y),
                                                     destination_extent.height);
    const auto scratch_begin = to_scratch(visible_begin);
    return ColorBlitScratchPlan{scratch_extent, region, vk::ImageCopy2{
        .srcSubresource = region.dstSubresource, .srcOffset = {scratch_begin.x, scratch_begin.y, 0},
        .dstSubresource = region.dstSubresource, .dstOffset = {visible_begin.x, visible_begin.y, 0},
        .extent = {static_cast<std::uint32_t>(visible_end_x - visible_begin.x),
                   static_cast<std::uint32_t>(visible_end_y - visible_begin.y), 1},
    }};
}

// A scratch plan requires a distinct, discardable image of the destination format
// and planned extent. Source and destination layouts and their dependencies belong to the caller.
[[nodiscard]] inline bool record_color_blit(
    const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination, vk::Image scratch,
    const ColorBlitPlan& plan, vk::Filter filter) {
    if (const auto* direct = std::get_if<vk::ImageBlit2>(&plan)) {
        color_blit_detail::record_blit(command, source, destination, *direct, filter);
        return true;
    }
    const auto* fallback = std::get_if<ColorBlitScratchPlan>(&plan);
    if (!fallback) {
        return false;
    }
    if (!scratch || scratch == source || scratch == destination) {
        throw std::invalid_argument("Fractional color blit requires a separate scratch image");
    }
    using Stage = vk::PipelineStageFlagBits2;
    vk::ImageMemoryBarrier2 barrier{
        .dstStageMask = Stage::eBlit, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = scratch,
        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1},
    };
    const vk::DependencyInfo dependency{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
    command.pipelineBarrier2(dependency);
    color_blit_detail::record_blit(command, source, scratch, fallback->blit, filter);
    barrier.srcStageMask = Stage::eBlit;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = Stage::eCopy;
    barrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
    barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
    barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
    command.pipelineBarrier2(dependency);
    command.copyImage2(vk::CopyImageInfo2{
        .srcImage = scratch, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = destination, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = 1, .pRegions = &fallback->copy,
    });
    return true;
}

} // namespace pirates::smoke
