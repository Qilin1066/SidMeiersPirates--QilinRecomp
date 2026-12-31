#include "vulkan_smoke.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace {

using Access = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;
using Stage = vk::PipelineStageFlagBits2;

constexpr vk::Format format = vk::Format::eA8UnormKHR;
constexpr vk::Extent3D extent{4, 2, 1};
constexpr auto usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc |
    vk::ImageUsageFlagBits::eTransferDst;
constexpr vk::ImageSubresourceLayers layer{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1};
constexpr vk::ImageSubresourceRange range{.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1};
constexpr std::array<std::uint8_t, 8> pixels{0x00, 0x01, 0x25, 0x4b, 0x7f, 0x80, 0xca, 0xff};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

vk::raii::DeviceMemory allocate(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                               const vk::MemoryRequirements& requirements, vk::MemoryPropertyFlags flags) {
    const auto types = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < types.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) && (types.memoryTypes[index].propertyFlags & flags) == flags) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = index});
        }
    }
    throw std::runtime_error("No matching memory type");
}

struct Image {
    vk::raii::DeviceMemory memory{nullptr};
    vk::raii::Image image;
    vk::raii::ImageView view{nullptr};

    Image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device)
        : image(device.createImage({.imageType = vk::ImageType::e2D, .format = format, .extent = extent,
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal, .usage = usage})) {
        memory = allocate(physical, device, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
        image.bindMemory(*memory, 0);
        view = device.createImageView({.image = *image, .viewType = vk::ImageViewType::e2D,
                                       .format = format, .subresourceRange = range});
    }
};

void transition(const vk::raii::CommandBuffer& command, vk::Image image, Layout old_layout, Layout new_layout,
                vk::PipelineStageFlags2 source_stage, vk::AccessFlags2 source_access, vk::AccessFlags2 target_access) {
    const vk::ImageMemoryBarrier2 barrier{.srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = Stage::eCopy, .dstAccessMask = target_access, .oldLayout = old_layout, .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = range};
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

void verify_a8_transfer(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family) {
    const Image source(physical, device), destination(physical, device);
    require(*source.view && *destination.view, "A8 color attachment image/view creation failed");

    vk::raii::DeviceMemory memory{nullptr};
    const auto staging = device.createBuffer({.size = 32, .usage = vk::BufferUsageFlagBits::eTransferSrc |
                                                                vk::BufferUsageFlagBits::eTransferDst});
    memory = allocate(physical, device, staging.getMemoryRequirements(),
                      vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
    staging.bindMemory(*memory, 0);
    auto* data = static_cast<std::uint8_t*>(memory.mapMemory(0, 32));
    std::memset(data, 0x5a, 32);
    std::memcpy(data + 4, pixels.data(), pixels.size());
    memory.unmapMemory();

    const auto queue = device.getQueue(family, 0);
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    transition(command, *source.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {}, Access::eTransferWrite);
    transition(command, *destination.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {}, Access::eTransferWrite);
    constexpr vk::BufferImageCopy upload{.bufferOffset = 4, .imageSubresource = layer, .imageExtent = extent};
    command.copyBufferToImage(*staging, *source.image, Layout::eTransferDstOptimal, upload);
    transition(command, *source.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
               Stage::eCopy, Access::eTransferWrite, Access::eTransferRead);
    constexpr vk::ImageCopy region{.srcSubresource = layer, .dstSubresource = layer, .extent = extent};
    command.copyImage(*source.image, Layout::eTransferSrcOptimal, *destination.image, Layout::eTransferDstOptimal, region);
    transition(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
               Stage::eCopy, Access::eTransferWrite, Access::eTransferRead);
    constexpr vk::BufferImageCopy download{.bufferOffset = 16, .imageSubresource = layer, .imageExtent = extent};
    command.copyImageToBuffer(*destination.image, Layout::eTransferSrcOptimal, *staging, download);
    const vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo submit{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &submit}, *fence);
    const auto completed = device.waitForFences(*fence, VK_TRUE, 30'000'000'000);
    if (completed != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("A8 transfer did not complete");
    }

    data = static_cast<std::uint8_t*>(memory.mapMemory(0, 32));
    const bool exact = std::equal(pixels.begin(), pixels.end(), data + 16) &&
        std::equal(pixels.begin(), pixels.end(), data + 4) &&
        std::all_of(data, data + 4, [](auto byte) { return byte == 0x5a; }) &&
        std::all_of(data + 12, data + 16, [](auto byte) { return byte == 0x5a; }) &&
        std::all_of(data + 24, data + 32, [](auto byte) { return byte == 0x5a; });
    memory.unmapMemory();
    require(exact, "A8 copy changed an alpha byte or transfer guard");
}

void verify_optional_maintenance5(pirates::smoke::VulkanValidationLog& log) {
    using pirates::smoke::create_device;
    using pirates::smoke::create_device_with_optional_maintenance5;
    using pirates::smoke::find_graphics_queue;
    const pirates::smoke::VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &log);
    const auto messenger = log.watch(instance);
    bool checked_device = false;
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (!adapter) {
            continue;
        }
        const auto extensions = physical.enumerateDeviceExtensionProperties();
        const auto advertised = std::ranges::any_of(extensions, [](const auto& extension) {
            return std::string_view(extension.extensionName.data()) == VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
        });
        const bool supported = advertised &&
            physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceMaintenance5FeaturesKHR>()
                .get<vk::PhysicalDeviceMaintenance5FeaturesKHR>().maintenance5;
        const auto ordinary = create_device(physical, adapter->queue_family);
        const auto optional = create_device_with_optional_maintenance5(physical, adapter->queue_family);
        constexpr auto command_name = "vkGetDeviceImageSubresourceLayoutKHR";
        require(!ordinary.getProcAddr(command_name), "Default device unexpectedly enables maintenance5 dispatch");
        require(optional.maintenance5_enabled == supported &&
                (optional.device.getProcAddr(command_name) != nullptr) == supported,
                "Incorrect optional maintenance5 enablement");
        checked_device = true;
        if (!supported) {
            continue;
        }
        try {
            const auto limits = physical.getImageFormatProperties(format, vk::ImageType::e2D, vk::ImageTiling::eOptimal, usage);
            if (!(limits.sampleCounts & vk::SampleCountFlagBits::e1) ||
                limits.maxExtent.width < extent.width || limits.maxExtent.height < extent.height) {
                continue;
            }
        } catch (const vk::FormatNotSupportedError&) {
            continue;
        }
        verify_a8_transfer(physical, optional.device, adapter->queue_family);
        log.require_clean();
        std::puts("PASS: maintenance5 dispatch opt-in and A8 attachment copies preserve 8 exact alpha bytes and guards");
        return;
    }
    log.require_clean();
    if (checked_device) {
        std::puts("PASS: default and optional maintenance5 dispatch match the advertised features");
    }
    std::puts("SKIP: no eligible device supports the maintenance5 A8 attachment transfer case");
}

void inject_messages(pirates::smoke::VulkanValidationLog& log) {
    const pirates::smoke::VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &log);
    const auto messenger = log.watch(instance);
    using Severity = vk::DebugUtilsMessageSeverityFlagBitsEXT;
    constexpr auto type = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral;
    const vk::DebugUtilsMessengerCallbackDataEXT message{
        .pMessageIdName = "pirates-validation-self-test",
        .pMessage = "Synthetic Vulkan debug message",
    };
    instance.submitDebugUtilsMessageEXT(Severity::eInfo, type, message);
    log.require_clean();
    instance.submitDebugUtilsMessageEXT(Severity::eWarning, type, message);
    instance.submitDebugUtilsMessageEXT(Severity::eError, type, message);
}

} // namespace

int main() {
    try {
        pirates::smoke::VulkanValidationLog log;
        if (!log.enabled()) {
            throw std::runtime_error("Set PIRATES_VULKAN_VALIDATION=1 for the validation messenger test");
        }
        verify_optional_maintenance5(log);
        log.require_clean();
        inject_messages(log);
        try {
            log.require_clean();
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) == "Vulkan validation reported 1 warning(s) and 1 error(s)") {
                std::puts("PASS: validation warnings and errors fail the check, and INFO messages are ignored");
                return 0;
            }
            throw;
        }
        throw std::runtime_error("The validation check accepted an injected warning and error");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
