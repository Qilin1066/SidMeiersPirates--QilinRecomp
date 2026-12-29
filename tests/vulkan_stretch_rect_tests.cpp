#include "vulkan_smoke.hpp"
#include "vulkan_stretch_rect.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates::smoke;
using Usage = vk::ImageUsageFlagBits;
using Feature = vk::FormatFeatureFlagBits;
using Aspect = vk::ImageAspectFlagBits;
using Stage = vk::PipelineStageFlagBits2;
using Access = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;

constexpr vk::Extent2D size{4, 4};
constexpr std::size_t texels = size.width * size.height;
constexpr auto depth_usage = Usage::eDepthStencilAttachment | Usage::eTransferSrc | Usage::eTransferDst;
constexpr auto depth_features = Feature::eDepthStencilAttachment | Feature::eTransferSrc | Feature::eTransferDst;
constexpr vk::ImageSubresourceRange depth_range{
    .aspectMask = Aspect::eDepth | Aspect::eStencil, .levelCount = 1, .layerCount = 1,
};

struct Planes {
    std::array<std::uint32_t, texels> depth;
    std::array<std::uint8_t, texels> stencil;
};

constexpr std::array transfer_regions{
    vk::BufferImageCopy{.imageSubresource = {.aspectMask = Aspect::eDepth, .layerCount = 1},
                        .imageExtent = {size.width, size.height, 1}},
    vk::BufferImageCopy{.bufferOffset = offsetof(Planes, stencil),
                        .imageSubresource = {.aspectMask = Aspect::eStencil, .layerCount = 1},
                        .imageExtent = {size.width, size.height, 1}},
};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check_planning() {
    constexpr StretchRectSurface depth{
        .format = vk::Format::eD24UnormS8Uint, .extent = size, .usage = depth_usage, .features = depth_features,
        .plain_depth_stencil = true,
    };
    constexpr auto color_features =
        Feature::eTransferSrc | Feature::eTransferDst | Feature::eBlitSrc | Feature::eBlitDst;
    constexpr StretchRectSurface color{
        .format = vk::Format::eR8G8B8A8Unorm, .extent = size, .usage = Usage::eTransferSrc | Usage::eTransferDst,
        .features = color_features,
    };
    const auto reject = [](const StretchRectSurface& from, const StretchRectSurface& to,
                           const StretchRectRequest& request = {}) {
        try {
            static_cast<void>(plan_stretch_rect(from, to, request));
        } catch (const std::invalid_argument&) {
            return;
        }
        throw std::runtime_error("Incompatible StretchRect was accepted");
    };
    const auto copy = plan_stretch_rect(depth, depth);
    require(copy.depth_stencil_format == depth.format && stretch_rect_destination_stage(copy) == Stage::eCopy,
            "Plain depth/stencil did not choose a whole-surface copy");
    reject(depth, depth, {.inside_scene = true});
    reject(depth, depth, {.same_image = true});
    reject(depth, depth, {.filter = StretchRectFilter::point});
    reject(depth, depth, {.destination = ColorBlitRect{{0, 0}, {3, 4}}});
    reject(depth, color);
    auto variant = depth;
    variant.format = vk::Format::eD32SfloatS8Uint;
    reject(depth, variant);
    variant = depth;
    variant.extent = vk::Extent2D{8, 4};
    reject(depth, variant);
    variant = depth;
    variant.discardable = true;
    reject(depth, variant);
    variant = depth;
    variant.plain_depth_stencil = false;
    reject(variant, depth);
    variant = depth;
    variant.samples = vk::SampleCountFlagBits::e2;
    reject(variant, depth);

    auto bgra = color;
    bgra.format = vk::Format::eB8G8R8A8Unorm;
    const auto point = plan_stretch_rect(bgra, color, {.filter = StretchRectFilter::point});
    require(!point.depth_stencil_format && point.filter == vk::Filter::eNearest &&
                stretch_rect_destination_stage(point) == Stage::eBlit,
            "BGRA-to-RGBA point filtering did not choose a blit");
    reject(bgra, color, {.filter = StretchRectFilter::linear});
    bgra.features |= Feature::eSampledImageFilterLinear;
    require(plan_stretch_rect(bgra, color, {.filter = StretchRectFilter::linear}).filter == vk::Filter::eLinear,
            "Supported linear filter was lost");
    reject(bgra, color, {.same_image = true});
    variant = color;
    variant.usage = Usage::eTransferSrc;
    reject(color, variant);
    variant = color;
    variant.format = vk::Format::eR8G8B8A8Uint;
    reject(color, variant);

    const auto empty = plan_stretch_rect(color, color, {.destination = ColorBlitRect{{4, 0}, {8, 4}}});
    const vk::raii::CommandBuffer no_command{nullptr};
    require(!stretch_rect_destination_stage(empty) && !record_stretch_rect(no_command, empty, {}, {}),
            "Empty StretchRect recorded Vulkan work");
}

vk::raii::DeviceMemory allocate(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& properties,
                                vk::MemoryRequirements requirements, vk::MemoryPropertyFlags flags) {
    for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type) {
        if ((requirements.memoryTypeBits & (1u << type)) && (properties.memoryTypes[type].propertyFlags & flags) == flags) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = type});
        }
    }
    throw std::runtime_error("No suitable Vulkan memory type for StretchRect test");
}

struct BoundImage {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
};

BoundImage make_image(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& memory_types,
                       vk::Format format) {
    auto image = device.createImage({
        .imageType = vk::ImageType::e2D, .format = format, .extent = {size.width, size.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal, .usage = depth_usage,
    });
    auto memory = allocate(device, memory_types, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    return {std::move(memory), std::move(image)};
}

struct BoundBuffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

BoundBuffer make_buffer(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& memory_types,
                         vk::BufferUsageFlagBits usage) {
    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    auto buffer = device.createBuffer({.size = sizeof(Planes), .usage = usage});
    auto memory = allocate(device, memory_types, buffer.getMemoryRequirements(), host);
    buffer.bindMemory(*memory, 0);
    return {std::move(memory), std::move(buffer)};
}

void image_barrier(const vk::raii::CommandBuffer& command, vk::Image image, Layout before, Layout after,
                   vk::PipelineStageFlags2 source_stage, vk::AccessFlags2 source_access,
                   vk::PipelineStageFlags2 destination_stage, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = destination_stage, .dstAccessMask = destination_access,
        .oldLayout = before, .newLayout = after, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = depth_range,
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

void check_gpu_copy(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family,
                    vk::Format format, vk::FormatFeatureFlags features) {
    const StretchRectSurface surface{
        .format = format, .extent = size, .usage = depth_usage, .features = features, .plain_depth_stencil = true,
    };
    const auto plan = plan_stretch_rect(surface, surface, {.source = ColorBlitRect{{0, 0}, {4, 4}}});
    const auto memory_types = physical.getMemoryProperties();
    const auto source = make_image(device, memory_types, format);
    const auto destination = make_image(device, memory_types, format);
    const auto upload = make_buffer(device, memory_types, vk::BufferUsageFlagBits::eTransferSrc);
    const auto readback = make_buffer(device, memory_types, vk::BufferUsageFlagBits::eTransferDst);

    Planes input{};
    const bool floating = format == vk::Format::eD32SfloatS8Uint;
    for (std::size_t index = 0; index < texels; ++index) {
        input.depth[index] = floating ? std::bit_cast<std::uint32_t>(static_cast<float>(index) / 16.0f)
                                     : 0x00123456u + static_cast<std::uint32_t>(index) * 0x00011223u;
        input.stencil[index] = static_cast<std::uint8_t>(7 + index * 13);
    }
    std::memcpy(upload.memory.mapMemory(0, sizeof(input)), &input, sizeof(input));
    upload.memory.unmapMemory();

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(command, *source.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                  Stage::eCopy, Access::eTransferWrite);
    command.copyBufferToImage(*upload.buffer, *source.image, Layout::eTransferDstOptimal, transfer_regions);
    image_barrier(command, *destination.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                  Stage::eClear, Access::eTransferWrite);
    command.clearDepthStencilImage(*destination.image, Layout::eTransferDstOptimal,
                                    vk::ClearDepthStencilValue{.depth = 0.99f, .stencil = 0xfe}, depth_range);
    image_barrier(command, *source.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
                  Stage::eCopy, Access::eTransferWrite, Stage::eCopy, Access::eTransferRead);
    image_barrier(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferDstOptimal,
                  Stage::eClear, Access::eTransferWrite, stretch_rect_destination_stage(plan), Access::eTransferWrite);
    require(record_stretch_rect(command, plan, *source.image, *destination.image), "Depth/stencil copy recorded no work");
    image_barrier(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
                  Stage::eCopy, Access::eTransferWrite, Stage::eCopy, Access::eTransferRead);
    command.copyImageToBuffer(*destination.image, Layout::eTransferSrcOptimal, *readback.buffer, transfer_regions);
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo submit{.commandBuffer = *command};
    device.getQueue(family, 0).submit2(vk::SubmitInfo2{
        .commandBufferInfoCount = 1, .pCommandBufferInfos = &submit,
    }, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("StretchRect depth/stencil copy timed out");
    }

    Planes observed{};
    std::memcpy(&observed, readback.memory.mapMemory(0, sizeof(observed)), sizeof(observed));
    readback.memory.unmapMemory();
    const auto depth_mask = floating ? 0xffffffffu : 0x00ffffffu;
    for (std::size_t index = 0; index < texels; ++index) {
        if ((observed.depth[index] & depth_mask) != input.depth[index] || observed.stencil[index] != input.stencil[index]) {
            throw std::runtime_error(std::format("StretchRect {} depth/stencil mismatch at texel {}", vk::to_string(format), index));
        }
    }
    std::printf("PASS: StretchRect copied all 16 depth and stencil values exactly for %s\n", vk::to_string(format).c_str());
}

void verify_gpu(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    bool tested = false;
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (physical.getProperties().apiVersion < VK_API_VERSION_1_3 ||
            !physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>()
                 .get<vk::PhysicalDeviceVulkan13Features>().synchronization2) {
            continue;
        }
        const auto families = physical.getQueueFamilyProperties();
        for (std::uint32_t family = 0; family < families.size(); ++family) {
            if (!families[family].queueCount || !(families[family].queueFlags & vk::QueueFlagBits::eGraphics)) {
                continue;
            }
            const auto device = create_device(physical, family);
            for (const auto format : {vk::Format::eD24UnormS8Uint, vk::Format::eD32SfloatS8Uint}) {
                const auto features = physical.getFormatProperties(format).optimalTilingFeatures;
                if ((features & depth_features) == depth_features) {
                    check_gpu_copy(physical, device, family, format, features);
                    tested = true;
                }
            }
            break;
        }
    }
    require(tested, "No Vulkan 1.3 graphics device supports combined depth/stencil transfers");
}

} // namespace

int main() {
    try {
        check_planning();
        VulkanValidationLog validation;
        verify_gpu(validation);
        validation.require_clean();
        std::puts("PASS: StretchRect surface validation and Vulkan dispatch");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
