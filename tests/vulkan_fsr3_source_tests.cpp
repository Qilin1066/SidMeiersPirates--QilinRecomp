#include "vulkan_smoke.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace pirates::smoke;
using Access = vk::AccessFlagBits2;
using Stage = vk::PipelineStageFlagBits2;
using Layout = vk::ImageLayout;

constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};

vk::raii::DeviceMemory allocate(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                               vk::MemoryRequirements requirements, vk::MemoryPropertyFlags properties) {
    const auto memory = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (memory.memoryTypes[index].propertyFlags & properties) == properties) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = index});
        }
    }
    throw std::runtime_error("No compatible memory for the FSR source-shader fixture");
}

struct Image {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    vk::raii::ImageView view;
};

Image make_image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                 vk::Extent3D extent, vk::Format format, vk::ImageUsageFlags usage) {
    auto image = device.createImage({
        .imageType = vk::ImageType::e2D, .format = format, .extent = extent,
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .usage = usage,
    });
    auto memory = allocate(physical, device, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    auto view = device.createImageView({.image = *image, .viewType = vk::ImageViewType::e2D,
                                       .format = format, .subresourceRange = color_range});
    return {std::move(memory), std::move(image), std::move(view)};
}

struct Buffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

Buffer make_buffer(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                   vk::DeviceSize size, vk::BufferUsageFlags usage) {
    auto buffer = device.createBuffer({.size = size, .usage = usage});
    auto memory = allocate(physical, device, buffer.getMemoryRequirements(),
                           vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
    buffer.bindMemory(*memory, 0);
    return {std::move(memory), std::move(buffer)};
}

void transition(const vk::raii::CommandBuffer& command, vk::Image image, Layout old_layout, Layout new_layout,
                Stage source, vk::AccessFlags2 source_access, Stage destination, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source, .srcAccessMask = source_access, .dstStageMask = destination,
        .dstAccessMask = destination_access, .oldLayout = old_layout, .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = color_range,
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

void clear_input(const vk::raii::CommandBuffer& command, vk::Image image, std::array<float, 4> rgba) {
    transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
               Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
    command.clearColorImage(image, Layout::eTransferDstOptimal, vk::ClearColorValue{.float32 = rgba}, color_range);
    transition(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
               Stage::eClear, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
}

std::vector<std::uint32_t> read_shader(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (!input || size <= 0 || size > 1024 * 1024 || size % sizeof(std::uint32_t) != 0) {
        throw std::runtime_error("Invalid FSR source-shader SPIR-V size");
    }
    std::vector<std::uint32_t> words(static_cast<std::size_t>(size) / sizeof(std::uint32_t));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(words.data()), size) || words.front() != 0x07230203) {
        throw std::runtime_error("Could not read the FSR source-shader SPIR-V");
    }
    return words;
}

void check_gpu(const std::filesystem::path& shader_path, const vk::raii::PhysicalDevice& physical,
               std::uint32_t family, bool luma) {
    const vk::Extent3D extent = luma ? vk::Extent3D{32, 32, 1} : vk::Extent3D{16, 8, 1};
    const auto pixels = extent.width * extent.height;
    const float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
                                                .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    const auto opaque = make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled);
    const auto composited = make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled);
    const auto mask = make_image(physical, device, extent, luma ? vk::Format::eR8Uint : vk::Format::eR8Unorm,
                                vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc);
    const auto readback = make_buffer(physical, device, pixels, vk::BufferUsageFlagBits::eTransferDst);
    const struct {
        float scale, threshold, binary;
        std::uint32_t flags;
    } reactive{1.f, 0.f, 0.f, 8}; // SDK USE_COMPONENTS_MAX.
    const struct {
        std::int32_t width, height;
        std::uint32_t pyramid_level, pyramid_levels, frame_index, transfer_function;
        float min_luminance, max_luminance;
    } optical_flow{32, 32, 0, 1, 0, 0, 0.f, 100.f}; // SDK sRGB transfer function.
    const auto constants_size = luma ? sizeof(optical_flow) : sizeof(reactive);
    const auto* constants_data = luma ? static_cast<const void*>(&optical_flow) : &reactive;
    const auto constants = make_buffer(physical, device, constants_size, vk::BufferUsageFlagBits::eUniformBuffer);
    std::memcpy(constants.memory.mapMemory(0, constants_size), constants_data, constants_size);
    constants.memory.unmapMemory();

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    const auto constants_binding = luma ? 256u : 257u;
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{0, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{1, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{128, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{constants_binding, Descriptor::eUniformBuffer, 1, stage, nullptr},
    };
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()), .pBindings = bindings.data()});
    constexpr std::array sizes{
        vk::DescriptorPoolSize{Descriptor::eSampledImage, 2},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 1},
        vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1},
    };
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                                     .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorImageInfo a{.imageView = *opaque.view, .imageLayout = Layout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo b{.imageView = *composited.view, .imageLayout = Layout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo c{.imageView = *mask.view, .imageLayout = Layout::eGeneral};
    const vk::DescriptorBufferInfo d{.buffer = *constants.buffer, .range = constants_size};
    const std::array writes{
        vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = Descriptor::eSampledImage, .pImageInfo = &a},
        vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 1, .descriptorCount = 1,
                               .descriptorType = Descriptor::eSampledImage, .pImageInfo = &b},
        vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 128, .descriptorCount = 1,
                               .descriptorType = Descriptor::eStorageImage, .pImageInfo = &c},
        vk::WriteDescriptorSet{.dstSet = set, .dstBinding = constants_binding, .descriptorCount = 1,
                               .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &d},
    };
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto words = read_shader(shader_path);
    const auto shader = create_shader_module(device, words);
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();

    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    clear_input(command, *opaque.image, {32.f / 255.f, 64.f / 255.f, 0.f, 1.f});
    clear_input(command, *composited.image, {192.f / 255.f, 96.f / 255.f, 64.f / 255.f, 1.f});
    transition(command, *mask.image, Layout::eUndefined, Layout::eGeneral,
               Stage::eNone, Access::eNone, Stage::eComputeShader, Access::eShaderStorageWrite);
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    const auto pixels_per_group = luma ? 32u : 8u;
    command.dispatch(extent.width / pixels_per_group, extent.height / pixels_per_group, 1);
    transition(command, *mask.image, Layout::eGeneral, Layout::eTransferSrcOptimal,
               Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
    const vk::BufferImageCopy2 region{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1}, .imageExtent = extent,
    };
    command.copyImageToBuffer2({.srcImage = *mask.image, .srcImageLayout = Layout::eTransferSrcOptimal,
                               .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
    constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
                                     .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("FSR source-shader readback timed out");
    }

    std::vector<std::uint8_t> output(pixels);
    std::memcpy(output.data(), readback.memory.mapMemory(0, pixels), pixels);
    readback.memory.unmapMemory();
    // Truncated Rec. 709 luma for RGB (32, 64, 0), or the maximum RGB delta for the reactive mask.
    const auto expected = luma ? static_cast<unsigned>(32.f * 0.2126f + 64.f * 0.7152f) : 160u;
    for (const auto value : output) {
        if (value != expected) {
            std::fprintf(stderr, "FSR %s got %u, expected %u\n", luma ? "optical-flow luma" : "reactive mask",
                         unsigned{value}, expected);
            throw std::runtime_error("Unexpected FSR readback pixel");
        }
    }
}

bool run(const std::filesystem::path& shader, VulkanValidationLog& validation, bool luma) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (!adapter || !(physical.getQueueFamilyProperties()[adapter->queue_family].queueFlags &
                          vk::QueueFlagBits::eCompute) || !physical.getFeatures().shaderStorageImageWriteWithoutFormat) {
            continue;
        }
        const auto formats = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(luma ? vk::Format::eR8Uint : vk::Format::eR8Unorm);
        if (!(formats.get<vk::FormatProperties3>().optimalTilingFeatures &
              vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat)) {
            continue;
        }
        check_gpu(shader, physical, adapter->queue_family, luma);
        return true;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const bool luma = argc == 3 && std::string_view(argv[2]) == "--framegen-luma";
        if (argc != 2 && !luma) {
            throw std::invalid_argument("Pass the validated FSR 3.1.6 SPIR-V path and --framegen-luma for optical flow");
        }
        VulkanValidationLog validation;
        const auto ran = run(argv[1], validation, luma);
        validation.require_clean();
        if (!ran) {
            std::puts("SKIP: no Vulkan device with R8 formatless storage writes");
            return 77;
        }
        std::puts(luma ? "PASS: source-built FSR 3.1.6 optical-flow luma matched all 1024 R8_UINT pixels"
                       : "PASS: source-built FSR 3.1.6 reactive mask matched all 128 R8 pixels");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
