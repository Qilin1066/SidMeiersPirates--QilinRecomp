#include "vulkan_display_overlay.hpp"
#include "vulkan_smoke.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates::smoke;
using Access = vk::AccessFlagBits2;
using Stage = vk::PipelineStageFlagBits2;
using Layout = vk::ImageLayout;
using Pixel = std::array<std::uint8_t, 4>;

constexpr vk::Extent2D extent{13, 10};
constexpr std::uint32_t pixel_count = extent.width * extent.height;
constexpr vk::DeviceSize image_bytes = pixel_count * sizeof(Pixel);
constexpr auto format = vk::Format::eR8G8B8A8Unorm;
constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr Pixel base{36, 75, 108, 144};
constexpr Pixel red{128, 0, 0, 128};
constexpr Pixel blue{0, 0, 128, 128};
using Pixels = std::array<Pixel, pixel_count>;

vk::raii::DeviceMemory allocate(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                               vk::MemoryRequirements requirements, vk::MemoryPropertyFlags flags) {
    const auto properties = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (properties.memoryTypes[index].propertyFlags & flags) == flags) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = index});
        }
    }
    throw std::runtime_error("No compatible Vulkan memory for the display overlay test");
}

struct Image {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    vk::raii::ImageView view;

    DisplayOverlayImage binding() const { return {*image, *view}; }
};

Image make_image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device) {
    vk::raii::DeviceMemory memory{nullptr};
    auto image = device.createImage({
        .imageType = vk::ImageType::e2D, .format = format, .extent = {extent.width, extent.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc,
    });
    memory = allocate(physical, device, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    auto view = device.createImageView({.image = *image, .viewType = vk::ImageViewType::e2D,
                                       .format = format, .subresourceRange = color_range});
    return {std::move(memory), std::move(image), std::move(view)};
}

void transition(const vk::raii::CommandBuffer& command, vk::Image image, Layout from, Layout to,
                Stage source, vk::AccessFlags2 source_access, Stage destination, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source, .srcAccessMask = source_access, .dstStageMask = destination,
        .dstAccessMask = destination_access, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = color_range,
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

constexpr vk::BufferImageCopy2 copy_region(vk::DeviceSize offset = 0) {
    return {
        .bufferOffset = offset, .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {extent.width, extent.height, 1},
    };
}

void upload(const vk::raii::CommandBuffer& command, vk::Buffer buffer, vk::Image image, vk::DeviceSize offset) {
    transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
               Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
    const auto copy = copy_region(offset);
    command.copyBufferToImage2({.srcBuffer = buffer, .dstImage = image, .dstImageLayout = Layout::eTransferDstOptimal,
                                .regionCount = 1, .pRegions = &copy});
    transition(command, image, Layout::eTransferDstOptimal, Layout::eGeneral, Stage::eCopy, Access::eTransferWrite,
               Stage::eComputeShader, Access::eShaderStorageRead | Access::eShaderStorageWrite);
}

bool covers_red(std::uint32_t x, std::uint32_t y) { return x >= 2 && x < 8 && y >= 2 && y < 7; }
bool covers_blue(std::uint32_t x, std::uint32_t y) { return x >= 5 && x < 11 && y >= 4 && y < 8; }

Pixel over(Pixel background, Pixel foreground) {
    for (std::size_t channel = 0; channel < background.size(); ++channel) {
        const auto retained = (background[channel] * (255u - foreground[3]) + 127u) / 255u;
        background[channel] = static_cast<std::uint8_t>(foreground[channel] + retained);
    }
    return background;
}

void check_pixels(const Pixels& pixels) {
    for (std::uint32_t y = 0; y < extent.height; ++y) {
        for (std::uint32_t x = 0; x < extent.width; ++x) {
            const bool first = covers_red(x, y);
            const bool second = covers_blue(x, y);
            auto expected = first ? over(base, red) : base;
            if (second) {
                expected = over(expected, blue);
            }
            const auto& actual = pixels[y * extent.width + x];
            for (std::size_t channel = 0; channel < actual.size(); ++channel) {
                const int error = int{actual[channel]} - int{expected[channel]};
                const int tolerance = first || second ? 1 : 0;
                if (error < -tolerance || error > tolerance) {
                    std::fprintf(stderr, "Overlay mismatch at (%u, %u), channel %zu: got %u, wanted %u\n",
                                 x, y, channel, unsigned{actual[channel]}, unsigned{expected[channel]});
                    throw std::runtime_error("Native display overlay readback differs from premultiplied source-over");
                }
            }
        }
    }
}

void check_gpu(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    const auto device = create_device(physical, family);
    const auto queue = device.getQueue(family, 0);
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto scene = make_image(physical, device);
    const auto first = make_image(physical, device);
    const auto second = make_image(physical, device);
    const VulkanDisplayOverlay lower(device, scene.binding(), first.binding(), extent);
    const VulkanDisplayOverlay upper(device, scene.binding(), second.binding(), extent);

    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    vk::raii::DeviceMemory staging_memory{nullptr};
    const auto staging = device.createBuffer({.size = 3 * image_bytes, .usage = vk::BufferUsageFlagBits::eTransferSrc});
    staging_memory = allocate(physical, device, staging.getMemoryRequirements(), host);
    staging.bindMemory(*staging_memory, 0);
    std::array<Pixels, 3> inputs{};
    inputs[0].fill(base);
    for (std::uint32_t y = 0; y < extent.height; ++y) {
        for (std::uint32_t x = 0; x < extent.width; ++x) {
            const auto index = y * extent.width + x;
            inputs[1][index] = covers_red(x, y) ? red : Pixel{};
            inputs[2][index] = covers_blue(x, y) ? blue : Pixel{};
        }
    }
    std::memcpy(staging_memory.mapMemory(0, 3 * image_bytes), inputs.data(), sizeof(inputs));
    staging_memory.unmapMemory();

    vk::raii::DeviceMemory readback_memory{nullptr};
    const auto readback = device.createBuffer({.size = image_bytes, .usage = vk::BufferUsageFlagBits::eTransferDst});
    readback_memory = allocate(physical, device, readback.getMemoryRequirements(), host);
    readback.bindMemory(*readback_memory, 0);

    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    upload(command, *staging, *scene.image, 0);
    upload(command, *staging, *first.image, image_bytes);
    upload(command, *staging, *second.image, 2 * image_bytes);
    lower.record(command);
    transition(command, *scene.image, Layout::eGeneral, Layout::eGeneral,
               Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eComputeShader,
               Access::eShaderStorageRead | Access::eShaderStorageWrite);
    upper.record(command);
    transition(command, *scene.image, Layout::eGeneral, Layout::eTransferSrcOptimal,
               Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
    constexpr auto copy = copy_region();
    command.copyImageToBuffer2({.srcImage = *scene.image, .srcImageLayout = Layout::eTransferSrcOptimal,
                                .dstBuffer = *readback, .regionCount = 1, .pRegions = &copy});
    constexpr vk::MemoryBarrier2 transfer{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &transfer});
    command.end();

    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Display overlay readback timed out");
    }

    Pixels output;
    std::memcpy(output.data(), readback_memory.mapMemory(0, image_bytes), sizeof(output));
    readback_memory.unmapMemory();
    check_pixels(output);
}

void run(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (adapter && (physical.getQueueFamilyProperties()[adapter->queue_family].queueFlags &
                        vk::QueueFlagBits::eCompute)) {
            check_gpu(physical, adapter->queue_family);
            return;
        }
    }
    throw std::runtime_error("No Vulkan 1.3 device with a combined graphics and compute queue");
}

} // namespace

int main() {
    try {
        VulkanValidationLog validation;
        run(validation);
        validation.require_clean();
        std::puts("PASS: native overlay preserves the border and composites two premultiplied layers in order");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
