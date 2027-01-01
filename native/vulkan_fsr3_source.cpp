#include "vulkan_fsr3_source.hpp"

#include <backend/vk/ffx_vk.h>
#include <upscalers/fsr3/include/ffx_fsr3upscaler.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pirates::smoke {
namespace {

void check_sdk(FfxErrorCode result, const char* operation) {
    if (result != FFX_OK) {
        throw std::runtime_error(std::string(operation) + " failed with FSR status " +
                                 std::to_string(static_cast<std::uint32_t>(result)));
    }
}

struct Context {
    alignas(std::max_align_t) FfxFsr3UpscalerContext handle{};
    bool ready{};

    ~Context() {
        if (ready) {
            ffxFsr3UpscalerContextDestroy(&handle);
        }
    }
};

struct SharedImage {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    FfxApiResource resource;
};

constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};

SharedImage make_shared_image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                              const FfxCreateResourceDescription& shared, VkFormat expected_format) {
    const auto& description = shared.resourceDescription;
    if (description.type != FFX_API_RESOURCE_TYPE_TEXTURE2D || description.depth != 1 ||
        description.mipCount != 1 || description.format != static_cast<std::uint32_t>(ffxGetSurfaceFormatVK(expected_format)) ||
        shared.initialState != FFX_API_RESOURCE_STATE_UNORDERED_ACCESS) {
        throw std::runtime_error("Unexpected FSR 3.1.6 shared resource description");
    }

    const vk::ImageCreateInfo info{
        .imageType = vk::ImageType::e2D, .format = static_cast<vk::Format>(expected_format),
        .extent = {description.width, description.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferDst,
    };
    vk::raii::DeviceMemory allocation{nullptr};
    auto image = device.createImage(info);
    const auto requirements = image.getMemoryRequirements();
    const auto memory = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (memory.memoryTypes[index].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
            allocation = device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = index});
            break;
        }
    }
    if (!*allocation) {
        throw std::runtime_error("No device-local memory for an FSR shared image");
    }
    image.bindMemory(*allocation, 0);
    const auto raw = static_cast<VkImage>(*image);
    const auto resource = ffxGetResourceVK(raw,
        ffxGetImageResourceDescriptionVK(raw, static_cast<const VkImageCreateInfo&>(info)),
        shared.name, shared.initialState);
    return {std::move(allocation), std::move(image), resource};
}

FfxApiResource frame_image(const Fsr3Image& image, vk::Extent2D size, VkImageUsageFlagBits usage,
                           FfxApiResourceState state) {
    const auto& info = image.create_info;
    if (!image.image || info.imageType != VK_IMAGE_TYPE_2D || info.extent.width != size.width ||
        info.extent.height != size.height || info.extent.depth != 1 || info.arrayLayers != 1 ||
        info.mipLevels != 1 || info.samples != VK_SAMPLE_COUNT_1_BIT || !(info.usage & usage) ||
        ffxGetSurfaceFormatVK(info.format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
        throw std::invalid_argument("Invalid image for source-built FSR 3.1.6");
    }
    return ffxGetResourceVK(image.image, ffxGetImageResourceDescriptionVK(image.image, info), L"Frame image", state);
}

} // namespace

struct VulkanFsr3Source::Impl {
    VkDeviceContext backend_device;
    std::vector<std::max_align_t> scratch;
    vk::Extent2D render_size;
    vk::Extent2D display_size;
    std::vector<SharedImage> shared_images;
    Context context;
    bool has_history{};

    Impl(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
         vk::Extent2D render, vk::Extent2D display)
        : backend_device{static_cast<VkDevice>(*device), static_cast<VkPhysicalDevice>(*physical),
                         device.getDispatcher()->vkGetDeviceProcAddr},
          render_size(render), display_size(display) {
        const auto bytes = ffxGetScratchMemorySizeVK(backend_device.vkPhysicalDevice, FFX_FSR3UPSCALER_CONTEXT_COUNT);
        if (!bytes) {
            throw std::runtime_error("Could not determine the Vulkan FSR backend scratch size");
        }
        scratch.resize(bytes / sizeof(std::max_align_t) + (bytes % sizeof(std::max_align_t) != 0));
        std::memset(scratch.data(), 0, bytes);

        FfxFsr3UpscalerContextDescription description{};
        check_sdk(ffxGetInterfaceVK(&description.backendInterface, &backend_device, scratch.data(),
                                   bytes, FFX_FSR3UPSCALER_CONTEXT_COUNT), "Create Vulkan FSR backend interface");
        description.maxRenderSize = {render.width, render.height};
        description.maxUpscaleSize = {display.width, display.height};
        check_sdk(ffxFsr3UpscalerContextCreate(&context.handle, &description), "Create source-built FSR 3.1.6 context");
        context.ready = true;

        FfxFsr3UpscalerSharedResourceDescriptions shared{};
        check_sdk(ffxFsr3UpscalerGetSharedResourceDescriptions(&context.handle, &shared),
                  "Get FSR shared resource descriptions");
        shared_images.reserve(3);
        shared_images.push_back(make_shared_image(physical, device, shared.dilatedDepth, VK_FORMAT_R32_SFLOAT));
        shared_images.push_back(make_shared_image(physical, device, shared.dilatedMotionVectors, VK_FORMAT_R16G16_SFLOAT));
        shared_images.push_back(make_shared_image(physical, device, shared.reconstructedPrevNearestDepth, VK_FORMAT_R32_UINT));
    }

    void prepare_shared(const vk::raii::CommandBuffer& command) const {
        std::array<vk::ImageMemoryBarrier2, 3> barriers{};
        for (std::size_t index = 0; index < barriers.size(); ++index) {
            barriers[index] = vk::ImageMemoryBarrier2{
                .srcStageMask = has_history ? vk::PipelineStageFlagBits2::eAllCommands : vk::PipelineStageFlagBits2::eNone,
                .srcAccessMask = has_history ? vk::AccessFlagBits2::eMemoryWrite : vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout = has_history ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = *shared_images[index].image, .subresourceRange = color_range,
            };
        }
        command.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<std::uint32_t>(barriers.size()),
                                  .pImageMemoryBarriers = barriers.data()});
    }
};

VulkanFsr3Source::VulkanFsr3Source(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                 Fsr3SourceEnabledFeatures enabled, vk::Extent2D render, vk::Extent2D display) {
    if (!*physical || !*device || !render.width || !render.height ||
        display.width < render.width || display.height < render.height ||
        !enabled.storage_read_without_format || !enabled.storage_write_without_format) {
        throw std::invalid_argument("Source-built FSR 3.1.6 requires valid extents and enabled formatless image access");
    }
    impl_ = std::make_unique<Impl>(physical, device, render, display);
}

VulkanFsr3Source::~VulkanFsr3Source() = default;

void VulkanFsr3Source::record(const vk::raii::CommandBuffer& command, const Fsr3Frame& frame) {
    if (!*command || !std::isfinite(frame.jitter_x) || !std::isfinite(frame.jitter_y) ||
        !std::isfinite(frame.delta_ms) || frame.delta_ms <= 0.f ||
        !std::isfinite(frame.near_plane) || frame.near_plane <= 0.f ||
        !std::isfinite(frame.far_plane) || frame.far_plane <= frame.near_plane ||
        !std::isfinite(frame.vertical_fov) || frame.vertical_fov <= 0.f ||
        frame.vertical_fov >= std::numbers::pi_v<float> || frame.output.image == frame.color.image ||
        frame.output.image == frame.depth.image || frame.output.image == frame.motion.image) {
        throw std::invalid_argument("Invalid source-built FSR 3.1.6 frame");
    }
    const auto render = impl_->render_size;
    const auto display = impl_->display_size;
    constexpr auto sampled = VK_IMAGE_USAGE_SAMPLED_BIT;
    constexpr auto read = FFX_API_RESOURCE_STATE_COMPUTE_READ;
    FfxFsr3UpscalerDispatchDescription description{};
    description.commandList = static_cast<VkCommandBuffer>(*command);
    description.color = frame_image(frame.color, render, sampled, read);
    description.depth = frame_image(frame.depth, render, sampled, read);
    description.motionVectors = frame_image(frame.motion, render, sampled, read);
    description.dilatedDepth = impl_->shared_images[0].resource;
    description.dilatedMotionVectors = impl_->shared_images[1].resource;
    description.reconstructedPrevNearestDepth = impl_->shared_images[2].resource;
    description.output = frame_image(frame.output, display, VK_IMAGE_USAGE_STORAGE_BIT,
                                     FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    description.jitterOffset = {frame.jitter_x, frame.jitter_y};
    description.motionVectorScale = {1.f, 1.f};
    description.renderSize = {render.width, render.height};
    description.upscaleSize = {display.width, display.height};
    description.frameTimeDelta = frame.delta_ms;
    description.preExposure = 1.f;
    description.reset = frame.reset || !impl_->has_history;
    description.cameraNear = frame.near_plane;
    description.cameraFar = frame.far_plane;
    description.cameraFovAngleVertical = frame.vertical_fov;
    description.viewSpaceToMetersFactor = 1.f;

    impl_->prepare_shared(command);
    check_sdk(ffxFsr3UpscalerContextDispatch(&impl_->context.handle, &description), "Record source-built FSR 3.1.6 frame");
    impl_->has_history = true;
}

} // namespace pirates::smoke
