#pragma once

#include "vulkan_color_blit.hpp"
#include "vulkan_depth_stencil_copy.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>

namespace pirates::smoke {

enum class StretchRectFilter { none, point, linear };

struct StretchRectSurface {
    vk::Format format{};
    vk::Extent2D extent{};
    vk::ImageUsageFlags usage{};
    vk::FormatFeatureFlags features{};
    vk::SampleCountFlagBits samples{vk::SampleCountFlagBits::e1};
    bool plain_depth_stencil{};
    bool discardable{};
};

struct StretchRectRequest {
    std::optional<ColorBlitRect> source{};
    std::optional<ColorBlitRect> destination{};
    StretchRectFilter filter{StretchRectFilter::none};
    bool inside_scene{};
    bool same_image{};
};

struct StretchRectLimits {
    vk::Extent2D output_scratch{};
    std::optional<vk::Extent2D> padded_source{};
};

struct StretchRectPlan {
    ColorBlitPlan color;
    std::optional<vk::Format> depth_stencil_format{};
    vk::Extent2D source_extent{};
    vk::Filter filter{vk::Filter::eNearest};
    bool in_place{};
};

struct StretchRectTemporaryImages {
    vk::Image scratch{};
    vk::Image padded_source{};
    vk::Image snapshot{};
};

namespace stretch_rect_detail {

inline ColorBlitRect full_rect(vk::Extent2D extent) {
    constexpr auto maximum = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    if (!extent.width || !extent.height || extent.width > maximum || extent.height > maximum) {
        throw std::invalid_argument("StretchRect surface dimensions must fit signed Vulkan image offsets");
    }
    return {{0, 0}, {static_cast<std::int32_t>(extent.width), static_cast<std::int32_t>(extent.height)}};
}

inline bool is_full(ColorBlitRect rectangle, ColorBlitRect full) noexcept {
    return rectangle.begin == full.begin && rectangle.end == full.end;
}

inline bool supported_color(vk::Format format) noexcept {
    return format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eB8G8R8A8Unorm ||
           format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eB8G8R8A8Srgb;
}

} // namespace stretch_rect_detail

// Surface facts should come from image creation and Vulkan format queries.
// Supported color formats are RGBA8/BGRA8 UNORM and sRGB. Plain depth/stencil
// surfaces support full, unfiltered copies when both surfaces match.
// Color snapshots are a backend feature. Guest adapters still apply driver caps
// and Direct3D restrictions on scaling between rectangles of the same surface.
[[nodiscard]] inline StretchRectPlan plan_stretch_rect(const StretchRectSurface& source,
                                                        const StretchRectSurface& destination,
                                                        const StretchRectRequest& request = {},
                                                        const StretchRectLimits& limits = {}) {
    using Usage = vk::ImageUsageFlagBits;
    using Feature = vk::FormatFeatureFlagBits;
    const auto source_full = stretch_rect_detail::full_rect(source.extent);
    const auto destination_full = stretch_rect_detail::full_rect(destination.extent);
    const auto source_rect = request.source.value_or(source_full);
    const auto destination_rect = request.destination.value_or(destination_full);
    if (source.samples != vk::SampleCountFlagBits::e1 || destination.samples != vk::SampleCountFlagBits::e1 ||
        !(source.usage & Usage::eTransferSrc) || !(destination.usage & Usage::eTransferDst) ||
        !(source.features & Feature::eTransferSrc) || !(destination.features & Feature::eTransferDst)) {
        throw std::invalid_argument("StretchRect requires single-sample images with transfer support");
    }
    if (depth_stencil_aspects(source.format) || depth_stencil_aspects(destination.format)) {
        if (!source.plain_depth_stencil || !destination.plain_depth_stencil ||
            !(source.usage & Usage::eDepthStencilAttachment) || !(destination.usage & Usage::eDepthStencilAttachment) ||
            !(source.features & Feature::eDepthStencilAttachment) ||
            !(destination.features & Feature::eDepthStencilAttachment) ||
            source.discardable || destination.discardable || request.inside_scene || request.same_image ||
            request.filter != StretchRectFilter::none || source.format != destination.format ||
            source.extent != destination.extent || !stretch_rect_detail::is_full(source_rect, source_full) ||
            !stretch_rect_detail::is_full(destination_rect, destination_full)) {
            throw std::invalid_argument("Depth/stencil StretchRect requires matching plain surfaces outside a scene");
        }
        return {.color = {}, .depth_stencil_format = source.format, .source_extent = source.extent};
    }
    if (!stretch_rect_detail::supported_color(source.format) ||
        !stretch_rect_detail::supported_color(destination.format) || !(source.features & Feature::eBlitSrc) ||
        !(destination.features & Feature::eBlitDst)) {
        throw std::invalid_argument("StretchRect color formats must support the requested Vulkan blit");
    }
    if (request.same_image &&
        (source.format != destination.format || source.extent != destination.extent ||
         !(source.usage & Usage::eTransferDst) || !(destination.usage & Usage::eTransferSrc))) {
        throw std::invalid_argument("An in-place StretchRect requires matching metadata and both transfer usages");
    }
    auto filter = vk::Filter::eNearest;
    switch (request.filter) {
    case StretchRectFilter::none:
    case StretchRectFilter::point:
        break;
    case StretchRectFilter::linear:
        if (!(source.features & Feature::eSampledImageFilterLinear)) {
            throw std::invalid_argument("The source format cannot be linearly filtered by Vulkan");
        }
        filter = vk::Filter::eLinear;
        break;
    default:
        throw std::invalid_argument("Unsupported StretchRect filter");
    }
    constexpr auto padding_features = Feature::eBlitDst | Feature::eTransferDst;
    const auto padding = (source.features & padding_features) == padding_features ? limits.padded_source : std::nullopt;
    return {
        .color = plan_color_blit(source_rect, source.extent, destination_rect, destination.extent,
                                 limits.output_scratch, padding),
        .source_extent = source.extent, .filter = filter, .in_place = request.same_image,
    };
}

[[nodiscard]] inline vk::PipelineStageFlags2 stretch_rect_destination_stage(const StretchRectPlan& plan) noexcept {
    using Stage = vk::PipelineStageFlagBits2;
    if (plan.depth_stencil_format || std::holds_alternative<ColorBlitScratchPlan>(plan.color)) {
        return Stage::eCopy;
    }
    return std::holds_alternative<vk::ImageBlit2>(plan.color) ? Stage::eBlit : vk::PipelineStageFlags2{};
}

// For distinct images, the caller prepares transfer-source and transfer-destination
// layouts and dependencies, and the recorder leaves both layouts intact.
// The in-place path starts and ends in transfer-source layout using a snapshot.
[[nodiscard]] inline bool record_stretch_rect(const vk::raii::CommandBuffer& command, const StretchRectPlan& plan,
                                               vk::Image source, vk::Image destination,
                                               const StretchRectTemporaryImages& temporary = {}) {
    if (!stretch_rect_destination_stage(plan)) {
        return false;
    }
    if (!source || !destination || (source == destination) != plan.in_place) {
        throw std::invalid_argument("StretchRect image handles do not match the planned aliasing");
    }
    if (plan.depth_stencil_format) {
        record_depth_stencil_copy(command, {source, *plan.depth_stencil_format, plan.source_extent},
                                   {destination, *plan.depth_stencil_format, plan.source_extent});
        return true;
    }
    if (plan.in_place) {
        return record_in_place_color_blit(command, source, plan.source_extent, temporary.snapshot, plan.color,
                                           plan.filter, temporary.scratch, temporary.padded_source);
    }
    return record_color_blit(command, source, destination, temporary.scratch, plan.color, plan.filter,
                             temporary.padded_source);
}

} // namespace pirates::smoke
