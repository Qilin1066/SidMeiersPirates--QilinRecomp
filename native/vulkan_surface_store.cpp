#include "vulkan_surface_store.hpp"

#include <atomic>
#include <limits>
#include <stdexcept>
#include <utility>

namespace pirates::smoke {
namespace {

using Usage = vk::ImageUsageFlagBits;
using Feature = vk::FormatFeatureFlagBits;
using Stage = vk::PipelineStageFlagBits2;

constexpr auto supported_usage = Usage::eTransferSrc | Usage::eTransferDst | Usage::eSampled |
                                 Usage::eStorage | Usage::eColorAttachment | Usage::eDepthStencilAttachment;
constexpr auto image_view_usage = Usage::eSampled | Usage::eStorage | Usage::eColorAttachment |
                                  Usage::eDepthStencilAttachment;
constexpr auto temporary_usage = Usage::eTransferSrc | Usage::eTransferDst;

VulkanSurfaceId next_surface_id() {
    static std::atomic<std::uint64_t> next{1};
    auto id = next.load(std::memory_order_relaxed);
    do {
        if (id == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("Vulkan surface IDs exhausted");
        }
    } while (!next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return VulkanSurfaceId{id};
}

vk::FormatFeatureFlags required_features(vk::ImageUsageFlags usage) {
    vk::FormatFeatureFlags features;
    for (const auto& [bit, feature] : {
            std::pair{Usage::eTransferSrc, Feature::eTransferSrc},
            std::pair{Usage::eTransferDst, Feature::eTransferDst},
            std::pair{Usage::eSampled, Feature::eSampledImage},
            std::pair{Usage::eStorage, Feature::eStorageImage},
            std::pair{Usage::eColorAttachment, Feature::eColorAttachment},
            std::pair{Usage::eDepthStencilAttachment, Feature::eDepthStencilAttachment},
        }) {
        if (usage & bit) {
            features |= feature;
        }
    }
    return features;
}

struct SurfaceSupport {
    vk::ImageAspectFlags depth;
    vk::FormatFeatureFlags features;
};

SurfaceSupport validate_surface(const vk::raii::PhysicalDevice& physical, const VulkanSurfaceDesc& desc) {
    const auto depth = depth_stencil_aspects(desc.format);
    constexpr auto alpha_target_usage = Usage::eColorAttachment | Usage::eTransferSrc | Usage::eTransferDst;
    const bool alpha_target = desc.format == vk::Format::eA8UnormKHR && desc.maintenance5_enabled &&
                              desc.usage == alpha_target_usage;
    if (!desc.extent.width || !desc.extent.height || !desc.usage || (desc.usage & ~supported_usage) ||
        (!depth && !stretch_rect_detail::supported_color(desc.format) && desc.format != vk::Format::eR5G6B5UnormPack16 &&
         desc.format != vk::Format::eA1R5G5B5UnormPack16 && !alpha_target) ||
        (depth && (desc.usage & (Usage::eColorAttachment | Usage::eStorage))) ||
        (!depth && ((desc.usage & Usage::eDepthStencilAttachment) || desc.discardable))) {
        throw std::invalid_argument("Invalid Vulkan surface description");
    }
    const auto features = physical.getFormatProperties(desc.format).optimalTilingFeatures;
    const auto required = required_features(desc.usage);
    if ((features & required) != required) {
        throw std::invalid_argument("Vulkan surface format lacks required usage features");
    }
    const auto limits = physical.getImageFormatProperties(desc.format, vk::ImageType::e2D,
                                                           vk::ImageTiling::eOptimal, desc.usage, {});
    if (desc.extent.width > limits.maxExtent.width || desc.extent.height > limits.maxExtent.height ||
        !(limits.sampleCounts & vk::SampleCountFlagBits::e1)) {
        throw std::invalid_argument("Vulkan surface exceeds image format limits");
    }
    return {depth, features};
}

vk::raii::DeviceMemory allocate_device_local(const vk::raii::PhysicalDevice& physical,
                                             const vk::raii::Device& device,
                                             const vk::raii::Image& image) {
    const auto requirements = image.getMemoryRequirements();
    const auto available = physical.getMemoryProperties();
    for (std::uint32_t type = 0; type < available.memoryTypeCount; ++type) {
        if ((requirements.memoryTypeBits & (1u << type)) &&
            (available.memoryTypes[type].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
            const vk::MemoryDedicatedAllocateInfo dedicated{.image = *image};
            return device.allocateMemory({
                .pNext = &dedicated, .allocationSize = requirements.size, .memoryTypeIndex = type,
            });
        }
    }
    throw std::runtime_error("No device-local memory type for Vulkan surface");
}

vk::Image temporary_handle(const VulkanSurfaceLease& image) noexcept {
    return image ? image->image() : vk::Image{};
}

} // namespace

VulkanSurface::VulkanSurface(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                             const VulkanSurfaceDesc& desc) {
    const auto [depth, features] = validate_surface(physical, desc);
    description_ = {
        .format = desc.format, .extent = desc.extent, .usage = desc.usage, .features = features,
        .plain_depth_stencil = static_cast<bool>(depth && (desc.usage & Usage::eDepthStencilAttachment)),
        .discardable = desc.discardable,
    };
    range_ = {
        .aspectMask = depth ? depth : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eColor},
        .levelCount = 1, .layerCount = 1,
    };
    image_ = device.createImage({
        .imageType = vk::ImageType::e2D, .format = desc.format,
        .extent = {desc.extent.width, desc.extent.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal, .usage = desc.usage,
    });
    memory_ = allocate_device_local(physical, device, image_);
    image_.bindMemory(*memory_, 0);
    if (desc.usage & image_view_usage) {
        view_ = device.createImageView({
            .image = *image_, .viewType = vk::ImageViewType::e2D, .format = desc.format, .subresourceRange = range_,
        });
    }
}

VulkanSurfaceBlit::VulkanSurfaceBlit(VulkanSurfaceLease source, VulkanSurfaceLease destination, StretchRectPlan plan)
    : source_(std::move(source)), destination_(std::move(destination)), plan_(std::move(plan)) {}

vk::PipelineStageFlags2 VulkanSurfaceBlit::source_stages() const noexcept {
    if (plan_.depth_stencil_format || (plan_.in_place && destination_stage())) {
        return Stage::eCopy;
    }
    if (const auto* scratch = std::get_if<ColorBlitScratchPlan>(&plan_.color); scratch && scratch->source_padding) {
        return Stage::eCopy | Stage::eBlit;
    }
    return destination_stage() ? vk::PipelineStageFlags2{Stage::eBlit} : vk::PipelineStageFlags2{};
}

vk::PipelineStageFlags2 VulkanSurfaceBlit::destination_stage() const noexcept {
    return stretch_rect_destination_stage(plan_);
}

bool VulkanSurfaceBlit::record(const vk::raii::CommandBuffer& command) {
    if (recorded_ || !source_ || !destination_) {
        throw std::logic_error("Vulkan surface blit work can only be recorded once");
    }
    if (destination_stage() && !*command) {
        throw std::invalid_argument("A nonempty Vulkan surface blit needs a command buffer");
    }
    const bool made_commands = record_stretch_rect(command, plan_, source_->image(), destination_->image(),
                                                    {temporary_handle(scratch_), temporary_handle(padded_source_),
                                                     temporary_handle(snapshot_)});
    recorded_ = true;
    return made_commands;
}

VulkanSurfaceStore::VulkanSurfaceStore(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device)
    : physical_(physical), device_(device) {
    const auto maximum = physical_.getProperties().limits.maxImageDimension2D;
    image_limit_ = vk::Extent2D{maximum, maximum};
}

bool VulkanSurfaceStore::supports(const VulkanSurfaceDesc& desc) const {
    try {
        static_cast<void>(validate_surface(physical_, desc));
        return true;
    } catch (const std::invalid_argument&) {
        return false;
    } catch (const vk::FormatNotSupportedError&) {
        return false;
    }
}

VulkanSurfaceLease VulkanSurfaceStore::allocate(const VulkanSurfaceDesc& desc) const {
    return VulkanSurfaceLease(new VulkanSurface(physical_, device_, desc));
}

VulkanSurfaceId VulkanSurfaceStore::create(const VulkanSurfaceDesc& desc) {
    auto surface = allocate(desc);
    const auto id = next_surface_id();
    surfaces_.emplace(id, std::move(surface));
    return id;
}

VulkanSurfaceLease VulkanSurfaceStore::acquire(VulkanSurfaceId id) const {
    const auto item = surfaces_.find(id);
    if (item == surfaces_.end()) {
        throw std::invalid_argument("Unknown Vulkan surface ID");
    }
    return item->second;
}

bool VulkanSurfaceStore::release(VulkanSurfaceId id) {
    return surfaces_.erase(id) != 0;
}

VulkanSurfaceBlit VulkanSurfaceStore::prepare_stretch_rect(VulkanSurfaceId source, VulkanSurfaceId destination,
                                                           StretchRectRequest request) const {
    auto from = acquire(source);
    auto to = acquire(destination);
    request.same_image = source == destination;
    auto plan = plan_stretch_rect(from->description(), to->description(), request, {image_limit_, image_limit_});
    VulkanSurfaceBlit work(std::move(from), std::move(to), std::move(plan));
    if (const auto* scratch = std::get_if<ColorBlitScratchPlan>(&work.plan_.color)) {
        work.scratch_ = allocate({work.destination_->description().format, scratch->extent, temporary_usage});
        if (scratch->source_padding) {
            work.padded_source_ = allocate({work.source_->description().format, scratch->source_padding->extent,
                                            temporary_usage});
        }
    }
    if (work.plan_.in_place && work.destination_stage()) {
        work.snapshot_ = allocate({work.source_->description().format, work.plan_.source_extent, temporary_usage});
    }
    return work;
}

} // namespace pirates::smoke
