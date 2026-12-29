#include "fsr3_temporal_inputs.hpp"
#include "vulkan_fsr3.hpp"
#include "vulkan_smoke.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {

using namespace pirates::smoke;
using Access = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;
using Stage = vk::PipelineStageFlagBits2;

constexpr vk::Extent2D render_size{128, 128};
constexpr vk::Extent2D display_size{256, 256};
constexpr vk::Format rgba = vk::Format::eR8G8B8A8Unorm;
constexpr vk::ImageSubresourceRange range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr vk::DeviceSize readback_bytes = vk::DeviceSize{display_size.width} * display_size.height * 4;

vk::raii::DeviceMemory allocate(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                               vk::MemoryRequirements requirements, vk::MemoryPropertyFlags flags) {
    const auto properties = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (properties.memoryTypes[index].propertyFlags & flags) == flags) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = index});
        }
    }
    throw std::runtime_error("No compatible Vulkan memory for the FSR 3 test");
}

struct Image {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    Fsr3Image description;
};

Image create_image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, vk::Extent2D size,
                   vk::Format format, vk::ImageUsageFlags usage) {
    const vk::ImageCreateInfo info{
        .imageType = vk::ImageType::e2D, .format = format, .extent = {size.width, size.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal, .usage = usage,
    };
    auto image = device.createImage(info);
    auto memory = allocate(physical, device, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    const Fsr3Image description{static_cast<VkImage>(*image), static_cast<const VkImageCreateInfo&>(info)};
    return {std::move(memory), std::move(image), description};
}

void image_barrier(const vk::raii::CommandBuffer& command, const Image& image, Layout old_layout, Layout new_layout,
                   vk::PipelineStageFlags2 source_stage, vk::AccessFlags2 source_access,
                   vk::PipelineStageFlags2 destination_stage, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source_stage, .srcAccessMask = source_access, .dstStageMask = destination_stage,
        .dstAccessMask = destination_access, .oldLayout = old_layout, .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = *image.image, .subresourceRange = range,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

void clear_input(const vk::raii::CommandBuffer& command, const Image& image, vk::ClearColorValue color, bool first) {
    image_barrier(command, image, first ? Layout::eUndefined : Layout::eShaderReadOnlyOptimal,
                  Layout::eTransferDstOptimal, first ? Stage::eNone : Stage::eComputeShader,
                  first ? Access::eNone : Access::eShaderSampledRead, Stage::eClear, Access::eTransferWrite);
    command.clearColorImage(*image.image, Layout::eTransferDstOptimal, color, range);
    image_barrier(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                  Stage::eClear, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
}

vk::raii::Device create_fsr_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    const auto core = physical.getFeatures();
    if (!core.shaderStorageImageWriteWithoutFormat) {
        throw std::runtime_error("The Vulkan FSR 3 test requires shader storage writes without a declared format");
    }
    const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
                                               vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features>();
    const auto& supported11 = features.get<vk::PhysicalDeviceVulkan11Features>();
    const auto& supported12 = features.get<vk::PhysicalDeviceVulkan12Features>();
    const auto& supported13 = features.get<vk::PhysicalDeviceVulkan13Features>();
    vk::PhysicalDeviceVulkan11Features enabled11{
        .storageBuffer16BitAccess = supported11.storageBuffer16BitAccess,
        .uniformAndStorageBuffer16BitAccess = supported11.uniformAndStorageBuffer16BitAccess,
        .storagePushConstant16 = supported11.storagePushConstant16,
    };
    vk::PhysicalDeviceVulkan12Features enabled12{.pNext = &enabled11, .shaderFloat16 = supported12.shaderFloat16};
    vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{
        .pNext = &enabled12, .computeDerivativeGroupLinear = VK_TRUE,
    };
    const vk::PhysicalDeviceVulkan13Features enabled13{
        .pNext = &derivatives, .subgroupSizeControl = supported13.subgroupSizeControl,
        .computeFullSubgroups = supported13.computeFullSubgroups, .synchronization2 = VK_TRUE,
    };
    constexpr float priority = 1;
    const vk::DeviceQueueCreateInfo queue{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const char* extensions[] = {VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME};
    return physical.createDevice({.pNext = &enabled13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                  .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions,
                                  .pEnabledFeatures = &core});
}

void check_pixels(const vk::raii::DeviceMemory& memory, const std::array<int, 3>& expected) {
    const auto* pixels = static_cast<const std::uint8_t*>(memory.mapMemory(0, readback_bytes));
    bool matches = true;
    // Sample the interior to avoid depending on a driver's handling of taps beyond the viewport.
    for (std::uint32_t y = 8; y < display_size.height - 8; y += 3) {
        for (std::uint32_t x = 8; x < display_size.width - 8; x += 3) {
            const auto* pixel = pixels + (y * display_size.width + x) * 4;
            for (std::size_t channel = 0; channel < expected.size(); ++channel) {
                matches &= std::abs(static_cast<int>(pixel[channel]) - expected[channel]) <= 8;
            }
        }
    }
    if (!matches) {
        const auto* center = pixels + ((display_size.height / 2) * display_size.width + display_size.width / 2) * 4;
        std::fprintf(stderr, "FSR 3 center RGB %u %u %u, expected %d %d %d\n",
                     unsigned{center[0]}, unsigned{center[1]}, unsigned{center[2]},
                     expected[0], expected[1], expected[2]);
    }
    memory.unmapMemory();
    if (!matches) {
        throw std::runtime_error("FSR 3 readback did not reproduce the synthetic scene color");
    }
}

void check_upscaling(const std::filesystem::path& dll, const vk::raii::PhysicalDevice& physical,
                     std::uint32_t family) {
    const auto device = create_fsr_device(physical, family);
    const auto queue = device.getQueue(family, 0);
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr auto input_usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
    constexpr auto output_usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                                  vk::ImageUsageFlagBits::eTransferDst;
    const auto color = create_image(physical, device, render_size, rgba, input_usage);
    const auto depth = create_image(physical, device, render_size, vk::Format::eR32Sfloat, input_usage);
    const auto motion = create_image(physical, device, render_size, vk::Format::eR16G16Sfloat, input_usage);
    const auto output = create_image(physical, device, display_size, rgba, output_usage);
    constexpr Fsr3EnabledFeatures enabled{
        .compute_derivative_group_linear = true,
        .storage_write_without_format = true,
    };
    VulkanFsr3 fsr(dll, static_cast<VkPhysicalDevice>(*physical), static_cast<VkDevice>(*device),
                   device.getDispatcher()->vkGetDeviceProcAddr, enabled,
                   static_cast<const VkExtent2D&>(render_size), static_cast<const VkExtent2D&>(display_size));

    for (unsigned frame = 0; frame < 3; ++frame) {
        const bool first = frame == 0;
        const bool cut = frame == 2;
        const auto expected = cut ? std::array{192, 64, 128} : std::array{64, 128, 192};
        vk::raii::DeviceMemory memory{nullptr};
        const auto readback = device.createBuffer({.size = readback_bytes,
                                                   .usage = vk::BufferUsageFlagBits::eTransferDst});
        memory = allocate(physical, device, readback.getMemoryRequirements(),
                          vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        readback.bindMemory(*memory, 0);
        const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        clear_input(command, color, vk::ClearColorValue{.float32 = std::array{float(expected[0]) / 255.f, float(expected[1]) / 255.f,
                                                float(expected[2]) / 255.f, 1.f}}, first);
        clear_input(command, depth, vk::ClearColorValue{.float32 = std::array{0.6f, 0.f, 0.f, 0.f}}, first);
        clear_input(command, motion, vk::ClearColorValue{.float32 = std::array<float, 4>{}}, first);
        image_barrier(command, output, first ? Layout::eUndefined : Layout::eTransferSrcOptimal,
                      Layout::eTransferDstOptimal, first ? Stage::eNone : Stage::eCopy,
                      first ? Access::eNone : Access::eTransferRead, Stage::eClear, Access::eTransferWrite);
        command.clearColorImage(*output.image, Layout::eTransferDstOptimal, vk::ClearColorValue{.float32 = std::array<float, 4>{}}, range);
        image_barrier(command, output, Layout::eTransferDstOptimal, Layout::eGeneral,
                      Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
                      Access::eShaderStorageRead | Access::eShaderStorageWrite);
        const auto jitter = fsr3_jitter(cut ? 0 : frame, render_size.width, display_size.width).value();
        fsr.record(static_cast<VkCommandBuffer>(*command),
                   {.color = color.description, .depth = depth.description, .motion = motion.description,
                    .output = output.description, .jitter_x = jitter.x, .jitter_y = jitter.y, .reset = cut});
        image_barrier(command, output, Layout::eGeneral, Layout::eTransferSrcOptimal,
                      Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        constexpr vk::BufferImageCopy2 copy{
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
            .imageExtent = {display_size.width, display_size.height, 1},
        };
        command.copyImageToBuffer2({.srcImage = *output.image, .srcImageLayout = Layout::eTransferSrcOptimal,
                                    .dstBuffer = *readback, .regionCount = 1, .pRegions = &copy});
        constexpr vk::MemoryBarrier2 host{
            .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
        };
        command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("FSR 3 readback timed out");
        }
        check_pixels(memory, expected);
    }
}

bool supports_sdk(const vk::raii::PhysicalDevice& physical) {
    const auto extensions = physical.enumerateDeviceExtensionProperties();
    if (!std::ranges::any_of(extensions, [](const auto& extension) {
            return std::string_view(extension.extensionName.data()) == VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
        })) {
        return false;
    }
    const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2,
                                               vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    return features.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageWriteWithoutFormat &&
           features.get<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>().computeDerivativeGroupLinear;
}

void check_feature_gate(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    const auto device = create_device(physical, family);
    for (const Fsr3EnabledFeatures enabled : {Fsr3EnabledFeatures{false, true}, Fsr3EnabledFeatures{true, false}}) {
        try {
            const VulkanFsr3 fsr({}, static_cast<VkPhysicalDevice>(*physical), static_cast<VkDevice>(*device),
                                 device.getDispatcher()->vkGetDeviceProcAddr, enabled,
                                 static_cast<const VkExtent2D&>(render_size),
                                 static_cast<const VkExtent2D&>(display_size));
        } catch (const std::invalid_argument& error) {
            if (std::string_view(error.what()).find("device must enable compute derivatives") != std::string_view::npos) {
                continue;
            }
            throw;
        }
        throw std::runtime_error("FSR SDK constructor accepted a device without every required enabled feature");
    }
}

bool run(const std::filesystem::path& dll, VulkanValidationLog& validation, bool feature_gate) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (!adapter || !(physical.getQueueFamilyProperties()[adapter->queue_family].queueFlags &
                          vk::QueueFlagBits::eCompute)) {
            continue;
        }
        if (feature_gate) {
            check_feature_gate(physical, adapter->queue_family);
            return true;
        }
        if (supports_sdk(physical)) {
            check_upscaling(dll, physical, adapter->queue_family);
            return true;
        }
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) {
            throw std::invalid_argument("Pass the absolute path to the AMD Vulkan FSR loader DLL");
        }
        VulkanValidationLog validation;
        const bool feature_gate = std::string_view(argv[1]) == "--check-feature-gate";
        const bool supported = run(std::filesystem::path(argv[1]), validation, feature_gate);
        validation.require_clean();
        if (feature_gate) {
            if (!supported) {
                throw std::runtime_error("No Vulkan 1.3 graphics/compute device for the FSR 3 feature-gate test");
            }
            std::puts("PASS: FSR 3.1.6 rejects individually missing enabled features before loading the SDK");
            return 0;
        }
        if (!supported) {
            std::puts("SKIP: no Vulkan 1.3 device with computeDerivativeGroupLinear and formatless storage writes");
            return 77;
        }
        std::puts("PASS: FSR 3.1.6 upscales three 128x128 frames to 256x256 and resets on a color cut");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
