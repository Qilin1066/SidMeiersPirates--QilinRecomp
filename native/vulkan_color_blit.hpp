#pragma once

#include <vulkan/vulkan_raii.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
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

struct ColorBlitSourcePadding {
    vk::Extent2D extent;
    vk::ImageCopy2 center;
    std::array<vk::ImageBlit2, 8> border;
    std::uint32_t border_count{};
};

struct ColorBlitScratchPlan {
    vk::Extent2D extent;
    vk::ImageBlit2 blit;
    vk::ImageCopy2 copy;
    std::optional<ColorBlitSourcePadding> source_padding;
};

using ColorBlitPlan = std::variant<std::monostate, vk::ImageBlit2, ColorBlitScratchPlan>;

namespace color_blit_detail {

inline constexpr vk::ImageSubresourceLayers layer{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1};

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

inline std::int32_t pixel_boundary(const Axis& axis, std::uint64_t position) {
    const auto divisor = axis.source.length;
    const auto offset = static_cast<std::int64_t>(position / divisor);
    auto remainder = position % divisor;
    auto whole = axis.destination.origin + offset;
    if (axis.destination.reversed) {
        whole = axis.destination.origin - offset;
        if (remainder) {
            --whole;
            remainder = divisor - remainder;
        }
    }
    // The first pixel center at or after this edge is ceil(edge - 0.5).
    return static_cast<std::int32_t>(whole + (2 * remainder > divisor ? 1 : 0));
}

inline vk::Extent2D checked_extent(std::uint64_t width, std::uint64_t height, vk::Extent2D limit) {
    constexpr auto offset_max = static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
    if (width > limit.width || height > limit.height || width > offset_max || height > offset_max) {
        throw std::length_error("Fractional color blit scratch image exceeds its extent limit");
    }
    return {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)};
}

struct PaddingBand {
    std::int32_t source_begin;
    std::int32_t source_end;
    std::int32_t padded_begin;
    std::int32_t padded_end;
};

inline std::array<PaddingBand, 3> padding_bands(std::uint32_t length, std::int32_t before, std::uint32_t total) {
    const auto end = static_cast<std::int32_t>(length);
    return {{{0, 1, 0, before}, {0, end, before, before + end},
             {end - 1, end, before + end, static_cast<std::int32_t>(total)}}};
}

inline ColorBlitSourcePadding make_source_padding(vk::Extent2D original, vk::Extent2D padded, vk::Offset2D origin) {
    ColorBlitSourcePadding padding{
        .extent = padded,
        .center = {
            .srcSubresource = layer, .dstSubresource = layer, .dstOffset = {origin.x, origin.y, 0},
            .extent = {original.width, original.height, 1},
        },
        .border = {},
    };
    const auto horizontal = padding_bands(original.width, origin.x, padded.width);
    const auto vertical = padding_bands(original.height, origin.y, padded.height);
    for (std::size_t y = 0; y < vertical.size(); ++y) {
        const auto& row = vertical[y];
        for (std::size_t x = 0; x < horizontal.size(); ++x) {
            const auto& column = horizontal[x];
            if ((x == 1 && y == 1) || row.padded_begin == row.padded_end || column.padded_begin == column.padded_end) {
                continue;
            }
            padding.border[padding.border_count++] = vk::ImageBlit2{
                .srcSubresource = layer,
                .srcOffsets = std::array{vk::Offset3D{column.source_begin, row.source_begin, 0},
                                         vk::Offset3D{column.source_end, row.source_end, 1}},
                .dstSubresource = layer,
                .dstOffsets = std::array{vk::Offset3D{column.padded_begin, row.padded_begin, 0},
                                         vk::Offset3D{column.padded_end, row.padded_end, 1}},
            };
        }
    }
    return padding;
}

inline void record_blit(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination,
                        const vk::ImageBlit2& region, vk::Filter filter) {
    if (source == destination) {
        throw std::invalid_argument("A same-image Vulkan color blit requires a source snapshot");
    }
    command.blitImage2(vk::BlitImageInfo2{
        .srcImage = source, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = destination, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = 1, .pRegions = &region, .filter = filter,
    });
}

inline void record_copy(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination,
                        const vk::ImageCopy2& region) {
    command.copyImage2(vk::CopyImageInfo2{
        .srcImage = source, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = destination, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = 1, .pRegions = &region,
    });
}

inline void transition_scratch(const vk::raii::CommandBuffer& command, vk::Image scratch,
                               vk::PipelineStageFlags2 write_stage, vk::PipelineStageFlags2 read_stage = {}) {
    const bool to_source = static_cast<bool>(read_stage);
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = to_source ? write_stage : vk::PipelineStageFlags2{},
        .srcAccessMask = to_source ? vk::AccessFlagBits2::eTransferWrite : vk::AccessFlags2{},
        .dstStageMask = to_source ? read_stage : write_stage,
        .dstAccessMask = to_source ? vk::AccessFlagBits2::eTransferRead : vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = to_source ? vk::ImageLayout::eTransferDstOptimal : vk::ImageLayout::eUndefined,
        .newLayout = to_source ? vk::ImageLayout::eTransferSrcOptimal : vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = scratch,
        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1},
    };
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

inline void fill_padded_source(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image padded,
                               const ColorBlitSourcePadding& padding) {
    using Stage = vk::PipelineStageFlagBits2;
    constexpr auto write = Stage::eCopy | Stage::eBlit;
    transition_scratch(command, padded, write);
    record_copy(command, source, padded, padding.center);
    command.blitImage2(vk::BlitImageInfo2{
        .srcImage = source, .srcImageLayout = vk::ImageLayout::eTransferSrcOptimal,
        .dstImage = padded, .dstImageLayout = vk::ImageLayout::eTransferDstOptimal,
        .regionCount = padding.border_count, .pRegions = padding.border.data(), .filter = vk::Filter::eNearest,
    });
    transition_scratch(command, padded, write, Stage::eBlit);
}

inline void validate_scratch_images(vk::Image source, vk::Image destination, vk::Image scratch,
                                    const ColorBlitScratchPlan& plan, vk::Image padded_source) {
    if (!scratch || scratch == source || scratch == destination) {
        throw std::invalid_argument("Fractional color blit requires a separate scratch image");
    }
    if (plan.source_padding &&
        (!padded_source || padded_source == source || padded_source == destination || padded_source == scratch)) {
        throw std::invalid_argument("Fractional source blit requires a separate padded source image");
    }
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
    using color_blit_detail::layer;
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

// Fractional clipping uses the full original transform through scratch storage.
// Copy only pixels whose centers lie in the half-open clipped destination rectangle.
// Optional source padding replicates edge texels when the original source rectangle is out of bounds.
[[nodiscard]] inline ColorBlitPlan plan_color_blit(
    ColorBlitRect source, vk::Extent2D source_extent, ColorBlitRect destination, vk::Extent2D destination_extent,
    vk::Extent2D scratch_limit, std::optional<vk::Extent2D> padding_limit = std::nullopt) {
    using namespace color_blit_detail;
    try {
        if (const auto direct = clip_color_blit(source, source_extent, destination, destination_extent)) {
            return *direct;
        }
        return std::monostate{};
    } catch (const FractionalOffset&) {
        // Preserve the original offset and scale through scratch instead of rounding the blit.
    }
    const auto x = intersect_axis(source.begin.x, source.end.x, source_extent.width,
                                  destination.begin.x, destination.end.x, destination_extent.width);
    const auto y = intersect_axis(source.begin.y, source.end.y, source_extent.height,
                                  destination.begin.y, destination.end.y, destination_extent.height);
    const auto [crop_left, crop_right] = std::minmax({pixel_boundary(x, x.begin), pixel_boundary(x, x.end)});
    const auto [crop_top, crop_bottom] = std::minmax({pixel_boundary(y, y.begin), pixel_boundary(y, y.end)});
    if (crop_left == crop_right || crop_top == crop_bottom) {
        return std::monostate{};
    }
    const auto src_left = std::min({0, source.begin.x, source.end.x});
    const auto src_top = std::min({0, source.begin.y, source.end.y});
    const auto src_right = std::max<std::int64_t>(source_extent.width, std::max(source.begin.x, source.end.x));
    const auto src_bottom = std::max<std::int64_t>(source_extent.height, std::max(source.begin.y, source.end.y));
    std::optional<ColorBlitSourcePadding> padding;
    if (src_left || src_top || src_right > source_extent.width || src_bottom > source_extent.height) {
        if (!padding_limit) {
            throw std::invalid_argument("Fractional blit with an out-of-bounds source requires source padding");
        }
        const auto extent = checked_extent(distance(src_left, src_right), distance(src_top, src_bottom), *padding_limit);
        const vk::Offset2D origin{-src_left, -src_top};
        padding = make_source_padding(source_extent, extent, origin);
        source = {{source.begin.x + origin.x, source.begin.y + origin.y},
                  {source.end.x + origin.x, source.end.y + origin.y}};
        source_extent = extent;
    }
    const auto scratch_extent = checked_extent(x.destination.length, y.destination.length, scratch_limit);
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
    const auto scratch_begin = to_scratch({crop_left, crop_top});
    return ColorBlitScratchPlan{scratch_extent, region, vk::ImageCopy2{
        .srcSubresource = region.dstSubresource, .srcOffset = {scratch_begin.x, scratch_begin.y, 0},
        .dstSubresource = region.dstSubresource, .dstOffset = {crop_left, crop_top, 0},
        .extent = {static_cast<std::uint32_t>(crop_right - crop_left),
                   static_cast<std::uint32_t>(crop_bottom - crop_top), 1},
    }, padding};
}

// A scratch plan requires a distinct, discardable image of the destination format and planned extent.
// A padding plan also needs a separate image of the source format with transfer and blit support.
// Source and destination layouts and their dependencies belong to the caller.
[[nodiscard]] inline bool record_color_blit(
    const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination, vk::Image scratch,
    const ColorBlitPlan& plan, vk::Filter filter, vk::Image padded_source = {}) {
    if (const auto* direct = std::get_if<vk::ImageBlit2>(&plan)) {
        color_blit_detail::record_blit(command, source, destination, *direct, filter);
        return true;
    }
    const auto* fallback = std::get_if<ColorBlitScratchPlan>(&plan);
    if (!fallback) {
        return false;
    }
    if (source == destination) {
        throw std::invalid_argument("A same-image Vulkan color blit requires a source snapshot");
    }
    color_blit_detail::validate_scratch_images(source, destination, scratch, *fallback, padded_source);
    if (fallback->source_padding) {
        color_blit_detail::fill_padded_source(command, source, padded_source, *fallback->source_padding);
        source = padded_source;
    }
    using Stage = vk::PipelineStageFlagBits2;
    color_blit_detail::transition_scratch(command, scratch, Stage::eBlit);
    color_blit_detail::record_blit(command, source, scratch, fallback->blit, filter);
    color_blit_detail::transition_scratch(command, scratch, Stage::eBlit, Stage::eCopy);
    color_blit_detail::record_copy(command, scratch, destination, fallback->copy);
    return true;
}

// The original image starts and ends in transfer-source layout. The caller makes
// prior writes available to transfer reads and provides a discardable same-format,
// same-extent snapshot whose memory is separate from the color image and scratch.
// An empty plan leaves the image untouched and needs no snapshot.
[[nodiscard]] inline bool record_in_place_color_blit(
    const vk::raii::CommandBuffer& command, vk::Image image, vk::Extent2D extent, vk::Image snapshot,
    const ColorBlitPlan& plan, vk::Filter filter, vk::Image scratch = {}, vk::Image padded_source = {}) {
    using Stage = vk::PipelineStageFlagBits2;
    if (std::holds_alternative<std::monostate>(plan)) {
        return false;
    }
    if (!snapshot || snapshot == image) {
        throw std::invalid_argument("In-place color blit requires a separate source snapshot");
    }
    const auto* fallback = std::get_if<ColorBlitScratchPlan>(&plan);
    if (fallback) {
        color_blit_detail::validate_scratch_images(snapshot, image, scratch, *fallback, padded_source);
    }
    color_blit_detail::transition_scratch(command, snapshot, Stage::eCopy);
    const vk::ImageCopy2 copy{
        .srcSubresource = color_blit_detail::layer, .dstSubresource = color_blit_detail::layer,
        .extent = {extent.width, extent.height, 1},
    };
    color_blit_detail::record_copy(command, image, snapshot, copy);
    color_blit_detail::transition_scratch(command, snapshot, Stage::eCopy, Stage::eCopy | Stage::eBlit);
    const auto write_stage = fallback ? Stage::eCopy : Stage::eBlit;
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = Stage::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
        .dstStageMask = write_stage, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eTransferSrcOptimal, .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1},
    };
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &target});
    static_cast<void>(record_color_blit(command, snapshot, image, scratch, plan, filter, padded_source));
    color_blit_detail::transition_scratch(command, image, write_stage, Stage::eCopy | Stage::eBlit);
    return true;
}

} // namespace pirates::smoke
