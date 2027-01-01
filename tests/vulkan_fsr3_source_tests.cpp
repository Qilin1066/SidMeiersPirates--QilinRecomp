#include "vulkan_smoke.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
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
                 vk::Extent3D extent, vk::Format format, vk::ImageUsageFlags usage, std::uint32_t mips = 1) {
    auto image = device.createImage({
        .imageType = vk::ImageType::e2D, .format = format, .extent = extent,
        .mipLevels = mips, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .usage = usage,
    });
    auto memory = allocate(physical, device, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    auto view = device.createImageView({.image = *image, .viewType = vk::ImageViewType::e2D,
                                       .format = format, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, mips, 0, 1}});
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
                Stage source, vk::AccessFlags2 source_access, Stage destination, vk::AccessFlags2 destination_access,
                const vk::ImageSubresourceRange& range = color_range) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source, .srcAccessMask = source_access, .dstStageMask = destination,
        .dstAccessMask = destination_access, .oldLayout = old_layout, .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = range,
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
               std::uint32_t family, bool luma, bool histogram) {
    constexpr std::uint32_t strata_per_axis = 3;
    constexpr std::uint32_t strata = strata_per_axis * strata_per_axis;
    constexpr std::uint32_t stratum_edge = 32;
    constexpr std::uint32_t bins = 256;
    constexpr std::uint32_t histogram_edge = stratum_edge * strata_per_axis;
    constexpr auto stratum_bin = [](std::uint32_t x, std::uint32_t y) {
        return static_cast<std::uint8_t>(17 + 19 * (y * strata_per_axis + x));
    };
    const vk::Extent3D extent = histogram ? vk::Extent3D{histogram_edge, histogram_edge, 1}
                                         : (luma ? vk::Extent3D{32, 32, 1} : vk::Extent3D{16, 8, 1});
    const auto output_extent = histogram ? vk::Extent3D{bins * strata, 1, 1} : extent;
    const auto pixels = output_extent.width * output_extent.height;
    const auto readback_size = histogram ? pixels * sizeof(std::uint32_t) : pixels;
    const float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageWriteWithoutFormat = histogram ? VK_FALSE : VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
                                                .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    const auto opaque = make_image(physical, device, extent, histogram ? vk::Format::eR8Uint : vk::Format::eR8G8B8A8Unorm, sampled);
    const auto composited = make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled);
    const auto output_format = histogram ? vk::Format::eR32Uint : (luma ? vk::Format::eR8Uint : vk::Format::eR8Unorm);
    const auto mask = make_image(physical, device, output_extent, output_format, vk::ImageUsageFlagBits::eStorage |
                                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
    const auto readback = make_buffer(physical, device, readback_size, vk::BufferUsageFlagBits::eTransferDst);
    const auto upload = histogram ? make_buffer(physical, device, histogram_edge * histogram_edge,
                                                 vk::BufferUsageFlagBits::eTransferSrc)
                                  : Buffer{nullptr, nullptr};
    const struct {
        float scale, threshold, binary;
        std::uint32_t flags;
    } reactive{1.f, 0.f, 0.f, 8}; // SDK USE_COMPONENTS_MAX.
    const struct {
        std::int32_t width, height;
        std::uint32_t pyramid_level, pyramid_levels, frame_index, transfer_function;
        float min_luminance, max_luminance;
    } optical_flow{static_cast<std::int32_t>(extent.width), static_cast<std::int32_t>(extent.height),
                   0, 1, 0, 0, 0.f, 100.f}; // SDK sRGB transfer function.
    const auto constants_size = luma || histogram ? sizeof(optical_flow) : sizeof(reactive);
    const auto* constants_data = luma || histogram ? static_cast<const void*>(&optical_flow) : &reactive;
    const auto constants = make_buffer(physical, device, constants_size, vk::BufferUsageFlagBits::eUniformBuffer);
    std::memcpy(constants.memory.mapMemory(0, constants_size), constants_data, constants_size);
    constants.memory.unmapMemory();

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    const auto constants_binding = luma || histogram ? 256u : 257u;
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
    if (histogram) {
        auto* const data = static_cast<std::uint8_t*>(upload.memory.mapMemory(0, histogram_edge * histogram_edge));
        for (std::uint32_t y = 0; y < histogram_edge; ++y) {
            for (std::uint32_t x = 0; x < histogram_edge; ++x) {
                data[y * histogram_edge + x] = stratum_bin(x / stratum_edge, y / stratum_edge);
            }
        }
        upload.memory.unmapMemory();
        transition(command, *opaque.image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
        const vk::BufferImageCopy2 region{
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1}, .imageExtent = extent,
        };
        command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = *opaque.image,
            .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
        transition(command, *opaque.image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
        transition(command, *mask.image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
        command.clearColorImage(*mask.image, Layout::eTransferDstOptimal, vk::ClearColorValue{.uint32 = {}}, color_range);
        transition(command, *mask.image, Layout::eTransferDstOptimal, Layout::eGeneral, Stage::eClear,
                   Access::eTransferWrite, Stage::eComputeShader, Access::eShaderStorageRead | Access::eShaderStorageWrite);
    } else {
        clear_input(command, *opaque.image, {32.f / 255.f, 64.f / 255.f, 0.f, 1.f});
        clear_input(command, *composited.image, {192.f / 255.f, 96.f / 255.f, 64.f / 255.f, 1.f});
        transition(command, *mask.image, Layout::eUndefined, Layout::eGeneral,
                   Stage::eNone, Access::eNone, Stage::eComputeShader, Access::eShaderStorageWrite);
    }
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    const auto pixels_per_group = luma ? 32u : 8u;
    if (histogram) {
        command.dispatch(1, 16, strata); // SDK dispatch coverage for 96-by-96 input.
    } else {
        command.dispatch(extent.width / pixels_per_group, extent.height / pixels_per_group, 1);
    }
    transition(command, *mask.image, Layout::eGeneral, Layout::eTransferSrcOptimal,
               Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
    const vk::BufferImageCopy2 region{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1}, .imageExtent = output_extent,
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

    if (histogram) {
        std::array<std::uint32_t, strata * bins> counts{};
        std::memcpy(counts.data(), readback.memory.mapMemory(0, readback_size), readback_size);
        readback.memory.unmapMemory();
        for (std::uint32_t stratum = 0; stratum < strata; ++stratum) {
            const auto active_bin = stratum_bin(stratum % strata_per_axis, stratum / strata_per_axis);
            for (std::uint32_t bin = 0; bin < bins; ++bin) {
                const auto expected = bin == active_bin ? stratum_edge * stratum_edge : 0;
                if (counts[stratum * bins + bin] != expected) {
                    throw std::runtime_error("FSR scene-change histogram differs from the exact per-stratum counts");
                }
            }
        }
        return;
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

void check_pyramid_gpu(const std::filesystem::path& shader_path, const vk::raii::PhysicalDevice& physical,
                       std::uint32_t family) {
    constexpr std::uint32_t edge = 64;
    constexpr std::uint32_t levels = 6;
    constexpr std::uint32_t level_pixels = 1365; // 32x32 through 1x1.
    constexpr auto usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                           vk::ImageUsageFlagBits::eTransferDst;
    const float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{
        .shaderStorageImageReadWithoutFormat = VK_TRUE, .shaderStorageImageWriteWithoutFormat = VK_TRUE,
    };
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
                                                .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    std::vector<Image> images;
    for (std::uint32_t level = 0; level <= levels; ++level) {
        const auto size = edge >> level;
        images.push_back(make_image(physical, device, {size, size, 1}, vk::Format::eR8Uint, usage));
    }
    constexpr auto quadrant = [](std::uint32_t x, std::uint32_t y, std::uint32_t half) {
        return static_cast<std::uint8_t>(20 + 40 * (x >= half) + 80 * (y >= half));
    };
    const auto upload = make_buffer(physical, device, edge * edge, vk::BufferUsageFlagBits::eTransferSrc);
    auto* const input = static_cast<std::uint8_t*>(upload.memory.mapMemory(0, edge * edge));
    for (std::uint32_t y = 0; y < edge; ++y) {
        for (std::uint32_t x = 0; x < edge; ++x) {
            input[y * edge + x] = quadrant(x, y, edge / 2);
        }
    }
    upload.memory.unmapMemory();
    const auto readback = make_buffer(physical, device, level_pixels, vk::BufferUsageFlagBits::eTransferDst);

    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr auto storage = vk::DescriptorType::eStorageImage;
    std::array<vk::DescriptorSetLayoutBinding, levels + 1> bindings{};
    for (std::uint32_t level = 0; level <= levels; ++level) {
        bindings[level] = vk::DescriptorSetLayoutBinding{128 + level, storage, 1, stage, nullptr};
    }
    const auto layout = device.createDescriptorSetLayout({.bindingCount = levels + 1, .pBindings = bindings.data()});
    constexpr vk::DescriptorPoolSize size{storage, levels + 1};
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                                     .pSetLayouts = &*layout});
    const auto set = *sets.front();
    std::array<vk::DescriptorImageInfo, levels + 1> infos{};
    std::array<vk::WriteDescriptorSet, levels + 1> writes{};
    for (std::uint32_t level = 0; level <= levels; ++level) {
        infos[level] = {.imageView = *images[level].view, .imageLayout = Layout::eGeneral};
        writes[level] = {.dstSet = set, .dstBinding = 128 + level, .descriptorCount = 1,
                         .descriptorType = storage, .pImageInfo = &infos[level]};
    }
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();

    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    transition(command, *images.front().image, Layout::eUndefined, Layout::eTransferDstOptimal,
               Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    constexpr vk::BufferImageCopy2 upload_region{.imageSubresource = layers, .imageExtent = {edge, edge, 1}};
    command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = *images.front().image,
        .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &upload_region});
    transition(command, *images.front().image, Layout::eTransferDstOptimal, Layout::eGeneral,
               Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderStorageRead);
    for (std::uint32_t level = 1; level <= levels; ++level) {
        transition(command, *images[level].image, Layout::eUndefined, Layout::eGeneral,
                   Stage::eNone, Access::eNone, Stage::eComputeShader, Access::eShaderStorageWrite);
    }
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    command.dispatch(1, 1, 1);

    vk::DeviceSize offset = 0;
    for (std::uint32_t level = 1; level <= levels; ++level) {
        const auto mip = edge >> level;
        transition(command, *images[level].image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        const vk::BufferImageCopy2 region{
            .bufferOffset = offset, .imageSubresource = layers, .imageExtent = {mip, mip, 1},
        };
        command.copyImageToBuffer2({.srcImage = *images[level].image, .srcImageLayout = Layout::eTransferSrcOptimal,
                                   .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
        offset += mip * mip;
    }
    constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
                                     .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("FSR optical-flow pyramid readback timed out");
    }
    std::array<std::uint8_t, level_pixels> output{};
    std::memcpy(output.data(), readback.memory.mapMemory(0, level_pixels), level_pixels);
    readback.memory.unmapMemory();
    std::size_t index = 0;
    for (std::uint32_t level = 1; level <= levels; ++level) {
        const auto mip = edge >> level;
        for (std::uint32_t y = 0; y < mip; ++y) {
            for (std::uint32_t x = 0; x < mip; ++x) {
                const auto expected = mip == 1 ? 80 : quadrant(x, y, mip / 2);
                if (output[index++] != expected) {
                    throw std::runtime_error("FSR optical-flow pyramid did not match the expected quadrant averages");
                }
            }
        }
    }
}

void check_divergence_gpu(const std::filesystem::path& shader_path, const vk::raii::PhysicalDevice& physical,
                          std::uint32_t family, bool changed) {
    constexpr std::uint32_t strata = 9;
    constexpr std::uint32_t shifts = 3;
    constexpr std::uint32_t histogram_bins = 256 * strata;
    constexpr std::array widths{histogram_bins, histogram_bins, shifts, 3u};
    constexpr std::array formats{vk::Format::eR32Uint, vk::Format::eR32Sfloat,
                                 vk::Format::eR32Uint, vk::Format::eR32Uint};
    constexpr auto usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                           vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr auto storage = vk::DescriptorType::eStorageImage;
    constexpr float probability = 1.f / 256.f;
    constexpr std::uint32_t changed_bin_count = 3;
    // The previous distribution alternates low/high bins, each pair summing to 2/256.
    constexpr float low = 1.f / 16384.f;
    constexpr float high = 127.f / 16384.f;
    constexpr std::array<std::uint32_t, 3> seeded_output{0x3f800000, 6, 0};
    constexpr auto words = 2u * histogram_bins + shifts + 3u;

    const float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info});
    const auto queue = device.getQueue(family, 0);
    std::vector<Image> images;
    std::array<vk::DescriptorSetLayoutBinding, widths.size()> bindings{};
    for (std::uint32_t i = 0; i < widths.size(); ++i) {
        images.push_back(make_image(physical, device, {widths[i], 1, 1}, formats[i], usage));
        bindings[i] = vk::DescriptorSetLayoutBinding{128 + i, storage, 1, stage, nullptr};
    }
    constexpr auto history_offset = seeded_output.size();
    std::array<std::uint32_t, history_offset + histogram_bins> seed{};
    std::ranges::copy(seeded_output, seed.begin());
    for (std::uint32_t i = 0; i < histogram_bins; ++i) {
        seed[history_offset + i] = std::bit_cast<std::uint32_t>(changed ? (i % 2 ? high : low) : probability);
    }
    const auto upload = make_buffer(physical, device, sizeof(seed), vk::BufferUsageFlagBits::eTransferSrc);
    std::memcpy(upload.memory.mapMemory(0, sizeof(seed)), seed.data(), sizeof(seed));
    upload.memory.unmapMemory();
    const auto readback = make_buffer(physical, device, words * sizeof(std::uint32_t), vk::BufferUsageFlagBits::eTransferDst);
    constexpr vk::DescriptorPoolSize size{storage, static_cast<std::uint32_t>(widths.size())};
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size});
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    std::array<vk::DescriptorImageInfo, widths.size()> infos{};
    std::array<vk::WriteDescriptorSet, widths.size()> writes{};
    for (std::uint32_t i = 0; i < widths.size(); ++i) {
        infos[i] = {.imageView = *images[i].view, .imageLayout = Layout::eGeneral};
        writes[i] = {.dstSet = set, .dstBinding = 128 + i, .descriptorCount = 1,
                     .descriptorType = storage, .pImageInfo = &infos[i]};
    }
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    for (std::uint32_t i = 0; i < widths.size(); ++i) {
        const bool seeded = i == 1 || i == widths.size() - 1;
        const auto transfer_stage = seeded ? Stage::eCopy : Stage::eClear;
        const auto image = *images[i].image;
        transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, transfer_stage, Access::eTransferWrite);
        if (seeded) {
            const vk::BufferImageCopy2 region{.bufferOffset = i == 1 ? sizeof(seeded_output) : 0,
                .imageSubresource = layers, .imageExtent = {widths[i], 1, 1}};
            command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = image,
                .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
        } else {
            const auto bin_count = i == 0 && changed ? changed_bin_count : 0;
            const vk::ClearColorValue clear{.uint32 = std::array{bin_count, 0u, 0u, 0u}};
            command.clearColorImage(image, Layout::eTransferDstOptimal, clear, color_range);
        }
        transition(command, image, Layout::eTransferDstOptimal, Layout::eGeneral, transfer_stage,
                   Access::eTransferWrite, Stage::eComputeShader, Access::eShaderStorageRead | Access::eShaderStorageWrite);
    }
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    command.dispatch(strata, shifts, 1);
    vk::DeviceSize offset = 0;
    for (std::uint32_t i = 0; i < widths.size(); ++i) {
        const auto image = *images[i].image;
        transition(command, image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        const vk::BufferImageCopy2 region{.bufferOffset = offset, .imageSubresource = layers, .imageExtent = {widths[i], 1, 1}};
        command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
                                   .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
        offset += widths[i] * sizeof(std::uint32_t);
    }
    constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
                                     .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("FSR scene-change divergence readback timed out");
    }
    std::array<std::uint32_t, words> result{};
    std::memcpy(result.data(), readback.memory.mapMemory(0, sizeof(result)), sizeof(result));
    readback.memory.unmapMemory();
    for (std::uint32_t i = 0; i < histogram_bins; ++i) {
        if (result[i] != 0 || result[histogram_bins + i] != std::bit_cast<std::uint32_t>(probability)) {
            throw std::runtime_error("FSR scene-change divergence did not clear or normalize a histogram bin");
        }
    }
    // Use the minimum of the three quantized CPU scores (0.909342, 0.907839, 0.907065)
    // and allow one aggregate quantization step.
    constexpr float changed_score = 0.907065f;
    const auto state = result.begin() + 2 * histogram_bins;
    const float score = std::bit_cast<float>(state[3]);
    if (!(changed ? std::abs(score - changed_score) <= 0.0000091f : score == 0.f)) {
        throw std::runtime_error("FSR scene-change divergence score " + std::to_string(score) +
                                 " differs from the CPU reference");
    }
    const std::array expected_state{0u, 0u, 0u, state[3],
        (seeded_output[1] << 1u) | static_cast<std::uint32_t>(changed), 0u};
    if (!std::equal(expected_state.begin(), expected_state.end(), state)) {
        throw std::runtime_error("FSR scene-change divergence did not advance history or reset the counters");
    }
    std::printf("PASS: FSR 3.1.6 %s scene score %.6f, history %u, %u normalized bins and reset counters\n",
                changed ? "changed" : "unchanged", score, state[4], histogram_bins);
}

void check_flow_v5_gpu(const std::filesystem::path& shader_path, const vk::raii::PhysicalDevice& physical,
                       std::uint32_t family, bool scene_changed, bool scale = false) {
    const std::uint32_t edge = scale ? 32 : 48;
    const std::uint32_t vectors = edge / (scale ? 4u : 8u);
    const vk::Extent3D luma_extent{edge, edge, 1};
    const vk::Extent3D flow_extent{vectors, vectors, 1};
    constexpr vk::Extent3D coarse_extent{4, 4, 1};
    constexpr vk::Extent3D scd_extent{3, 1, 1};
    constexpr std::int16_t dx = 3, dy = -2;
    constexpr auto luma_usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage_usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst |
                                   vk::ImageUsageFlagBits::eTransferSrc;
    const float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{
        .robustImageAccess = scale ? VK_TRUE : VK_FALSE, .synchronization2 = VK_TRUE,
    };
    const vk::PhysicalDeviceFeatures features{
        .shaderStorageImageReadWithoutFormat = VK_TRUE, .shaderStorageImageWriteWithoutFormat = VK_TRUE,
    };
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
                                                .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    const std::array main_images{
        make_image(physical, device, luma_extent, vk::Format::eR8Uint, luma_usage),
        make_image(physical, device, luma_extent, vk::Format::eR8Uint, luma_usage),
        make_image(physical, device, flow_extent, vk::Format::eR16G16Sint, storage_usage),
        make_image(physical, device, scd_extent, vk::Format::eR32Uint, storage_usage),
    };
    const auto coarse = scale ? std::make_optional(make_image(physical, device, coarse_extent, vk::Format::eR16G16Sint, luma_usage))
                              : std::nullopt;
    std::vector<const Image*> images;
    for (const auto& image : main_images) {
        images.push_back(&image);
    }
    if (coarse) {
        images.push_back(&*coarse);
    }
    const auto display_edge = static_cast<std::int32_t>(scale ? 2 * edge : edge);
    const struct {
        std::int32_t width, height;
        std::uint32_t pyramid_level, pyramid_levels, frame_index, transfer_function;
        float min_luminance, max_luminance;
    } constants{display_edge, display_edge, scale ? 1u : 0u, scale ? 2u : 1u, 6, 0, 0.f, 100.f};
    const auto uniform = make_buffer(physical, device, sizeof(constants), vk::BufferUsageFlagBits::eUniformBuffer);
    std::memcpy(uniform.memory.mapMemory(0, sizeof(constants)), &constants, sizeof(constants));
    uniform.memory.unmapMemory();

    using Vector = std::array<std::int16_t, 2>;
    const auto pixels = edge * edge;
    const std::array<std::uint32_t, 3> scd{0, scene_changed ? 1u : 0u, 0};
    const auto coarse_offset = 2 * pixels + sizeof(scd);
    std::array<Vector, coarse_extent.width * coarse_extent.height> coarse_vectors{};
    const auto upload_size = coarse_offset + (scale ? sizeof(coarse_vectors) : 0);
    const auto upload = make_buffer(physical, device, upload_size, vk::BufferUsageFlagBits::eTransferSrc);
    auto* const input = static_cast<std::uint8_t*>(upload.memory.mapMemory(0, upload_size));
    constexpr auto texel = [](std::uint32_t x, std::uint32_t y) {
        auto bits = x * 0x9e3779b9u ^ y * 0x85ebca6bu;
        bits ^= bits >> 16;
        bits *= 0x7feb352du;
        return static_cast<std::uint8_t>(bits >> 24);
    };
    for (std::uint32_t y = 0; y < edge; ++y) {
        for (std::uint32_t x = 0; x < edge; ++x) {
            input[y * edge + x] = texel(x + dx, y + (dy + 8));
            input[pixels + y * edge + x] = texel(x, y + 8);
        }
    }
    std::memcpy(input + 2 * pixels, scd.data(), sizeof(scd));
    if (scale) {
        // Each interior four-candidate search sees the exact translation
        // alongside incorrect candidates. The checkerboard also exercises
        // cases where the first candidate must lose.
        for (std::uint32_t y = 0; y < coarse_extent.height; ++y) {
            for (std::uint32_t x = 0; x < coarse_extent.width; ++x) {
                coarse_vectors[y * coarse_extent.width + x] = (x + y) % 2 == 0 ? Vector{-1, 1} : Vector{dx, dy};
            }
        }
        std::memcpy(input + coarse_offset, coarse_vectors.data(), sizeof(coarse_vectors));
    }
    upload.memory.unmapMemory();
    const auto readback = make_buffer(physical, device, vectors * vectors * sizeof(Vector), vk::BufferUsageFlagBits::eTransferDst);

    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr auto sampled = vk::DescriptorType::eSampledImage;
    constexpr auto storage = vk::DescriptorType::eStorageImage;
    constexpr auto buffer_descriptor = vk::DescriptorType::eUniformBuffer;
    std::vector bindings{
        vk::DescriptorSetLayoutBinding{0, sampled, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{1, sampled, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{128, storage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{129, storage, 1, stage, nullptr},
    };
    if (scale) {
        bindings.push_back(vk::DescriptorSetLayoutBinding{2, sampled, 1, stage, nullptr});
    }
    bindings.push_back(vk::DescriptorSetLayoutBinding{256, buffer_descriptor, 1, stage, nullptr});
    const std::array sizes{vk::DescriptorPoolSize{sampled, scale ? 3u : 2u}, vk::DescriptorPoolSize{storage, 2},
                               vk::DescriptorPoolSize{buffer_descriptor, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    std::vector<vk::DescriptorImageInfo> infos(images.size());
    std::vector<vk::WriteDescriptorSet> writes(bindings.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        infos[i] = {.imageView = *images[i]->view,
                    .imageLayout = bindings[i].descriptorType == sampled ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
        writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                     .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
    }
    const vk::DescriptorBufferInfo buffer_info{.buffer = *uniform.buffer, .range = sizeof(constants)};
    writes.back() = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                     .descriptorType = buffer_descriptor, .pBufferInfo = &buffer_info};
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    for (std::uint32_t i = 0; i < images.size(); ++i) {
        const auto image = *images[i]->image;
        const auto transfer_stage = i == 2 ? Stage::eClear : Stage::eCopy;
        transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal, Stage::eNone, Access::eNone,
                   transfer_stage, Access::eTransferWrite);
        if (i == 2) {
            command.clearColorImage(image, Layout::eTransferDstOptimal,
                vk::ClearColorValue{.int32 = std::array{9, -9, 0, 0}}, color_range);
        } else {
            const vk::BufferImageCopy2 region{
                .bufferOffset = i < 2 ? i * pixels : (i == 3 ? 2 * pixels : coarse_offset), .imageSubresource = layers,
                .imageExtent = i < 2 ? luma_extent : (i == 3 ? scd_extent : coarse_extent),
            };
            command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = image,
                .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
        }
        const auto storage_access = Access::eShaderStorageRead | (i == 2 ? Access::eShaderStorageWrite : Access::eNone);
        transition(command, image, Layout::eTransferDstOptimal, infos[i].imageLayout, transfer_stage, Access::eTransferWrite,
                   Stage::eComputeShader, bindings[i].descriptorType == sampled ? Access::eShaderSampledRead : storage_access);
    }
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    const auto groups = scale ? vectors / 4 : edge / 16;
    command.dispatch(groups, groups, 1);
    transition(command, *images[2]->image, Layout::eGeneral, Layout::eTransferSrcOptimal, Stage::eComputeShader,
               Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
    const vk::BufferImageCopy2 region{.imageSubresource = layers, .imageExtent = flow_extent};
    command.copyImageToBuffer2({.srcImage = *images[2]->image, .srcImageLayout = Layout::eTransferSrcOptimal,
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
        throw std::runtime_error("FSR optical-flow V5 readback timed out");
    }
    std::vector<Vector> result(vectors * vectors);
    const auto result_bytes = result.size() * sizeof(Vector);
    std::memcpy(result.data(), readback.memory.mapMemory(0, result_bytes), result_bytes);
    readback.memory.unmapMemory();
    if (scene_changed) {
        if (!std::ranges::all_of(result, [](const auto& value) { return value == Vector{}; })) {
            throw std::runtime_error("FSR optical-flow V5 did not reset all vectors after a scene change");
        }
        return;
    }
    const auto expected = scale ? Vector{2 * dx, 2 * dy} : Vector{dx, dy};
    for (std::uint32_t y = 1; y < vectors - 1; ++y) {
        for (std::uint32_t x = 1; x < vectors - 1; ++x) {
            const auto& value = result[y * vectors + x];
            if (value != expected) {
                std::fprintf(stderr, "FSR optical-flow V5 (%u, %u) got (%d, %d), expected (%d, %d)\n",
                             x, y, int{value[0]}, int{value[1]}, int{expected[0]}, int{expected[1]});
                throw std::runtime_error("FSR optical-flow V5 did not recover known interior motion");
            }
        }
    }
}

void check_filter_v5_gpu(const std::filesystem::path& shader_path, const vk::raii::PhysicalDevice& physical,
                         std::uint32_t family) {
    using Vector = std::array<std::int16_t, 2>;
    constexpr vk::Extent3D extent{16, 8, 1};
    constexpr auto count = extent.width * extent.height;
    constexpr Vector left{-4, 3}, right{2, -7};
    constexpr auto format = vk::Format::eR16G16Sint;
    constexpr auto transfer_sample = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
    constexpr auto storage_transfer = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc;

    std::array<Vector, count> values{};
    for (std::uint32_t y = 0; y < extent.height; ++y) {
        for (std::uint32_t x = 0; x < extent.width; ++x) {
            values[y * extent.width + x] = x < extent.width / 2 ? left : right;
        }
    }
    values[4 * extent.width + 3] = {27, -21};

    const float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.robustImageAccess = VK_TRUE, .synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
                                                .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    const auto before = make_image(physical, device, extent, format, transfer_sample);
    const auto filtered = make_image(physical, device, extent, format, storage_transfer);
    const auto upload = make_buffer(physical, device, sizeof(values), vk::BufferUsageFlagBits::eTransferSrc);
    const auto readback = make_buffer(physical, device, sizeof(values), vk::BufferUsageFlagBits::eTransferDst);
    std::memcpy(upload.memory.mapMemory(0, sizeof(values)), values.data(), sizeof(values));
    upload.memory.unmapMemory();

    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr auto sampled = vk::DescriptorType::eSampledImage;
    constexpr auto storage = vk::DescriptorType::eStorageImage;
    constexpr std::array bindings{vk::DescriptorSetLayoutBinding{0, sampled, 1, stage, nullptr},
                                  vk::DescriptorSetLayoutBinding{128, storage, 1, stage, nullptr}};
    constexpr std::array sizes{vk::DescriptorPoolSize{sampled, 1}, vk::DescriptorPoolSize{storage, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = 2, .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorImageInfo input_info{.imageView = *before.view, .imageLayout = Layout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo output_info{.imageView = *filtered.view, .imageLayout = Layout::eGeneral};
    const std::array writes{
        vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = sampled, .pImageInfo = &input_info},
        vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 128, .descriptorCount = 1,
                               .descriptorType = storage, .pImageInfo = &output_info},
    };
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    transition(command, *before.image, Layout::eUndefined, Layout::eTransferDstOptimal,
               Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
    constexpr vk::BufferImageCopy2 region{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1}, .imageExtent = extent,
    };
    command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = *before.image,
        .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
    transition(command, *before.image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
               Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
    transition(command, *filtered.image, Layout::eUndefined, Layout::eGeneral,
               Stage::eNone, Access::eNone, Stage::eComputeShader, Access::eShaderStorageWrite);
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    command.dispatch(extent.width / 16, extent.height / 4, 1);
    transition(command, *filtered.image, Layout::eGeneral, Layout::eTransferSrcOptimal,
               Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
    command.copyImageToBuffer2({.srcImage = *filtered.image, .srcImageLayout = Layout::eTransferSrcOptimal,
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
        throw std::runtime_error("FSR optical-flow V5 filter readback timed out");
    }
    std::memcpy(values.data(), readback.memory.mapMemory(0, sizeof(values)), sizeof(values));
    readback.memory.unmapMemory();
    for (std::uint32_t y = 1; y + 1 < extent.height; ++y) {
        for (std::uint32_t x = 1; x + 1 < extent.width; ++x) {
            const auto expected = x < extent.width / 2 ? left : right;
            if (values[y * extent.width + x] != expected) {
                throw std::runtime_error("FSR optical-flow V5 filter did not preserve the interior regions and reject the outlier");
            }
        }
    }
}

void check_interpolation_setup_gpu(const std::filesystem::path& shader_path,
                                   const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    constexpr vk::Extent3D extent{16, 16, 1};
    constexpr vk::Extent3D scene_extent{3, 1, 1};
    constexpr auto pixel_bytes = extent.width * extent.height * 2;
    constexpr std::array seeded_counters{41u, 7u, 0xa5a5a5a5u, 0x5a5a5a5au};
    // DXC's DX-layout cbFI contains 192 bytes with the reset word at byte 44.
    constexpr std::size_t reset_word = 44 / sizeof(std::uint32_t);
    std::array<std::uint32_t, 192 / sizeof(std::uint32_t)> constants_data{};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    const auto upload = make_buffer(physical, device, scene_extent.width * sizeof(std::uint32_t),
                                    vk::BufferUsageFlagBits::eTransferSrc);
    const auto counters = make_buffer(physical, device, sizeof(seeded_counters), vk::BufferUsageFlagBits::eStorageBuffer);
    const auto constants = make_buffer(physical, device, sizeof(constants_data), vk::BufferUsageFlagBits::eUniformBuffer);
    const auto readback = make_buffer(physical, device, pixel_bytes, vk::BufferUsageFlagBits::eTransferDst);

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::array bindings{
        vk::DescriptorSetLayoutBinding{0, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{132, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{133, Descriptor::eStorageBuffer, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{256, Descriptor::eUniformBuffer, 1, stage, nullptr},
    };
    constexpr std::array sizes{
        vk::DescriptorPoolSize{Descriptor::eSampledImage, 1},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 1},
        vk::DescriptorPoolSize{Descriptor::eStorageBuffer, 1},
        vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1},
    };
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                                     .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    struct Case {
        const char* name;
        std::uint32_t history, reset, expected_index;
    };
    constexpr std::array cases{
        Case{"unchanged", 0x10, 0, 8},
        Case{"changed", 0x08, 0, 0},
        Case{"explicit reset", 0x10, 1, 0},
    };
    const auto write = [](const Buffer& buffer, const auto& values) {
        std::memcpy(buffer.memory.mapMemory(0, sizeof(values)), values.data(), sizeof(values));
        buffer.memory.unmapMemory();
    };
    for (const auto& [name, history, reset, expected_index] : cases) {
        const std::array scene_data{0xffu, history, 0xffu};
        constants_data[reset_word] = reset;
        write(upload, scene_data);
        write(counters, seeded_counters);
        write(constants, constants_data);
        const auto scene = make_image(physical, device, scene_extent, vk::Format::eR32Uint,
                                      vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        const auto mask = make_image(physical, device, extent, vk::Format::eR8G8Unorm,
            vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc);
        const vk::DescriptorImageInfo input{.imageView = *scene.view, .imageLayout = Layout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo output{.imageView = *mask.view, .imageLayout = Layout::eGeneral};
        const vk::DescriptorBufferInfo state{.buffer = *counters.buffer, .range = sizeof(seeded_counters)};
        const vk::DescriptorBufferInfo params{.buffer = *constants.buffer, .range = sizeof(constants_data)};
        const std::array writes{
            vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                                   .descriptorType = Descriptor::eSampledImage, .pImageInfo = &input},
            vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 132, .descriptorCount = 1,
                                   .descriptorType = Descriptor::eStorageImage, .pImageInfo = &output},
            vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 133, .descriptorCount = 1,
                                   .descriptorType = Descriptor::eStorageBuffer, .pBufferInfo = &state},
            vk::WriteDescriptorSet{.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                                   .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &params},
        };
        device.updateDescriptorSets(writes, {});
        const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        transition(command, *scene.image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
        constexpr vk::BufferImageCopy2 scene_copy{.imageSubresource = layers, .imageExtent = scene_extent};
        command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = *scene.image,
            .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &scene_copy});
        transition(command, *scene.image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
        transition(command, *mask.image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
        constexpr vk::ClearColorValue seed{.float32 = std::array{1.f, 0.5f, 0.f, 0.f}};
        command.clearColorImage(*mask.image, Layout::eTransferDstOptimal, seed, color_range);
        transition(command, *mask.image, Layout::eTransferDstOptimal, Layout::eGeneral,
                   Stage::eClear, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderStorageWrite);
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        command.dispatch(extent.width / 8, extent.height / 8, 1);
        transition(command, *mask.image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        constexpr vk::BufferImageCopy2 mask_copy{.imageSubresource = layers, .imageExtent = extent};
        command.copyImageToBuffer2({.srcImage = *mask.image, .srcImageLayout = Layout::eTransferSrcOptimal,
            .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &mask_copy});
        constexpr vk::MemoryBarrier2 host{
            .srcStageMask = Stage::eComputeShader | Stage::eCopy,
            .srcAccessMask = Access::eShaderStorageWrite | Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
        };
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("FSR frame-interpolation setup readback timed out");
        }
        std::array<std::uint8_t, pixel_bytes> pixels{};
        std::memcpy(pixels.data(), readback.memory.mapMemory(0, sizeof(pixels)), sizeof(pixels));
        readback.memory.unmapMemory();
        std::array<std::uint32_t, seeded_counters.size()> values{};
        std::memcpy(values.data(), counters.memory.mapMemory(0, sizeof(values)), sizeof(values));
        counters.memory.unmapMemory();
        const std::array expected{0u, expected_index, seeded_counters[2], seeded_counters[3]};
        if (values != expected || !std::ranges::all_of(pixels, [](auto value) { return value == 0; })) {
            throw std::runtime_error(std::string("FSR frame-interpolation setup wrote unexpected output for ") + name);
        }
        std::printf("PASS: FSR frame-interpolation setup %s, frame index %u, %u cleared RG8 pixels, intact canaries\n",
                    name, values[1], extent.width * extent.height);
    }
}

void check_interpolation_reconstruct_gpu(const std::filesystem::path& shader_path,
                                         const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    constexpr int side = 8;
    constexpr int pixels = side * side;
    constexpr int center_x = 3;
    constexpr int center_y = 4;
    constexpr int center = center_y * side + center_x;
    constexpr auto depth_near = std::bit_cast<std::uint32_t>(0.25f);
    constexpr auto depth_far = std::bit_cast<std::uint32_t>(0.75f);
    constexpr auto clear_depth = std::bit_cast<std::uint32_t>(1.f);
    constexpr auto word = sizeof(std::uint32_t);
    constexpr vk::Extent3D extent{side, side, 1};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.robustImageAccess = VK_TRUE, .synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageExtendedFormats = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst;
    const std::array images{
        make_image(physical, device, extent, vk::Format::eR32G32Sfloat, sampled),
        make_image(physical, device, extent, vk::Format::eR32Sfloat, sampled),
        make_image(physical, device, extent, vk::Format::eR32Uint, storage),
        make_image(physical, device, extent, vk::Format::eR32G32Sfloat, storage),
        make_image(physical, device, extent, vk::Format::eR32Sfloat, storage),
    };
    std::array<std::uint32_t, 3 * pixels> input{};
    for (int i = 0; i < pixels; ++i) {
        input[2 * i] = std::bit_cast<std::uint32_t>(i == center ? 2.f : 1.f);
        input[2 * i + 1] = std::bit_cast<std::uint32_t>(-1.f);
        input[2 * pixels + i] = i == center ? depth_near : depth_far;
    }
    // DX-layout cbFI uses render/display sizes at offsets 0/8 and the motion scale at 168.
    std::array<std::uint32_t, 192 / word> params{};
    std::fill_n(params.begin(), 4, side);
    params[168 / word] = params[172 / word] = std::bit_cast<std::uint32_t>(1.f / side);
    const auto upload = make_buffer(physical, device, sizeof(input), vk::BufferUsageFlagBits::eTransferSrc);
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    std::array<std::uint32_t, 4 * pixels> result{};
    const auto readback = make_buffer(physical, device, sizeof(result), vk::BufferUsageFlagBits::eTransferDst);
    std::memcpy(upload.memory.mapMemory(0, sizeof(input)), input.data(), sizeof(input));
    upload.memory.unmapMemory();
    std::memcpy(constants.memory.mapMemory(0, sizeof(params)), params.data(), sizeof(params));
    constants.memory.unmapMemory();

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::array bindings{
        vk::DescriptorSetLayoutBinding{0, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{1, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{128, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{129, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{130, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{256, Descriptor::eUniformBuffer, 1, stage, nullptr},
    };
    constexpr std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, 2},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 3}, vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                                     .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorBufferInfo cb{.buffer = *constants.buffer, .range = sizeof(params)};
    std::array<vk::DescriptorImageInfo, images.size()> infos{};
    std::array<vk::WriteDescriptorSet, bindings.size()> writes{};
    for (std::size_t i = 0; i < images.size(); ++i) {
        infos[i] = {.imageView = *images[i].view, .imageLayout = i < 2 ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
        writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                     .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
    }
    writes.back() = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                     .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &cb};
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    for (std::size_t i = 0; i < 2; ++i) {
        const auto image = *images[i].image;
        transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
        const vk::BufferImageCopy2 region{.bufferOffset = i * 2 * pixels * word, .imageSubresource = layers,
                                           .imageExtent = extent};
        command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = image,
            .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
        transition(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
    }
    const auto reconstructed = *images[2].image;
    transition(command, reconstructed, Layout::eUndefined, Layout::eTransferDstOptimal,
               Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
    constexpr vk::ClearColorValue seed{.uint32 = std::array{clear_depth, 0u, 0u, 0u}};
    command.clearColorImage(reconstructed, Layout::eTransferDstOptimal, seed, color_range);
    transition(command, reconstructed, Layout::eTransferDstOptimal, Layout::eGeneral,
               Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
               Access::eShaderStorageRead | Access::eShaderStorageWrite);
    for (std::size_t i = 3; i < images.size(); ++i) {
        transition(command, *images[i].image, Layout::eUndefined, Layout::eGeneral,
                   Stage::eNone, Access::eNone, Stage::eComputeShader, Access::eShaderStorageWrite);
    }
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    command.dispatch(1, 1, 1);
    constexpr std::array byte_offsets{0 * word, pixels * word, 3 * pixels * word};
    for (std::size_t i = 2; i < images.size(); ++i) {
        const auto image = *images[i].image;
        transition(command, image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        const vk::BufferImageCopy2 region{.bufferOffset = byte_offsets[i - 2], .imageSubresource = layers,
                                           .imageExtent = extent};
        command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
            .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
    }
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("FSR frame-interpolation reconstruction readback timed out");
    }
    std::memcpy(result.data(), readback.memory.mapMemory(0, sizeof(result)), sizeof(result));
    readback.memory.unmapMemory();
    std::array<std::uint32_t, pixels> expected_reconstruction{};
    expected_reconstruction.fill(clear_depth);
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const auto i = y * side + x;
            const bool foreground = std::abs(x - center_x) <= 1 && std::abs(y - center_y) <= 1;
            const int offset_x = foreground ? 2 : 1;
            const auto depth = foreground ? depth_near : depth_far;
            if (result[3 * pixels + i] != depth ||
                result[pixels + 2 * i] != std::bit_cast<std::uint32_t>(static_cast<float>(offset_x) / side) ||
                result[pixels + 2 * i + 1] != std::bit_cast<std::uint32_t>(-1.f / side)) {
                throw std::runtime_error("FSR frame-interpolation depth or motion dilation mismatch");
            }
            if (x + offset_x < side && y > 0) {
                auto& destination = expected_reconstruction[(y - 1) * side + x + offset_x];
                destination = std::min(destination, depth);
            }
        }
    }
    if (!std::ranges::equal(expected_reconstruction, std::span(result).first(pixels))) {
        throw std::runtime_error("FSR frame-interpolation atomic previous-depth reconstruction mismatch");
    }
    std::printf("PASS: FSR frame-interpolation reconstruction matched dilated depth, motion and reprojected depth on %d pixels\n",
                pixels);
}

void check_interpolation_previous_depth_gpu(const std::filesystem::path& shader_path,
                                            const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    constexpr std::uint32_t side = 8;
    constexpr auto pixels = side * side;
    constexpr auto center = 4 * side + 3;
    constexpr auto near_depth = std::bit_cast<std::uint32_t>(0.25f);
    constexpr auto far_depth = std::bit_cast<std::uint32_t>(0.75f);
    constexpr auto clear_depth = std::bit_cast<std::uint32_t>(1.f);
    constexpr vk::Extent3D extent{side, side, 1};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info});
    const auto queue = device.getQueue(family, 0);
    const auto sampler = device.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge});
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst;
    std::array<std::uint32_t, 3 * pixels> input{};
    std::fill_n(input.begin() + 2 * pixels, pixels, far_depth);
    input[2 * pixels + center] = near_depth;
    std::array<std::uint32_t, 48> params{}; // 192-byte DX-layout cbFI
    params[0] = params[1] = side; // renderSize
    const auto upload = make_buffer(physical, device, sizeof(input), vk::BufferUsageFlagBits::eTransferSrc);
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    std::array<std::uint32_t, pixels> result{};
    const auto readback = make_buffer(physical, device, sizeof(result), vk::BufferUsageFlagBits::eTransferDst);
    std::memcpy(constants.memory.mapMemory(0, sizeof(params)), params.data(), sizeof(params));
    constants.memory.unmapMemory();

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::array bindings{
        vk::DescriptorSetLayoutBinding{0, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{1, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{3, Descriptor::eSampledImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{128, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{256, Descriptor::eUniformBuffer, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{320, Descriptor::eSampler, 1, stage, nullptr},
    };
    constexpr std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, 3},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 1}, vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1},
        vk::DescriptorPoolSize{Descriptor::eSampler, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorBufferInfo cb{.buffer = *constants.buffer, .range = sizeof(params)};
    const vk::DescriptorImageInfo linear_clamp{.sampler = *sampler};
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    constexpr auto diagonal = center - side + 1;
    struct Case {
        const char* name;
        float motion_pixels;
        std::array<std::uint32_t, 4> near_targets;
        std::uint32_t source_depth;
    };
    constexpr std::array cases{
        Case{"stationary", 0.f, {center, center, center, center}, near_depth},
        Case{"integer collision", 2.f, {diagonal, diagonal, diagonal, diagonal}, clear_depth},
        Case{"bilinear collision", 1.f, {center, center + 1, center - side, diagonal}, near_depth},
    };
    for (const auto& [name, motion_pixels, near_targets, source_depth] : cases) {
        input[2 * center] = std::bit_cast<std::uint32_t>(motion_pixels / side);
        input[2 * center + 1] = std::bit_cast<std::uint32_t>(-motion_pixels / side);
        std::memcpy(upload.memory.mapMemory(0, sizeof(input)), input.data(), sizeof(input));
        upload.memory.unmapMemory();
        const std::array images{
            make_image(physical, device, extent, vk::Format::eR32G32Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eR32Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eR32G32Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eR32Uint, storage),
        };
        std::array<vk::DescriptorImageInfo, images.size()> infos{};
        std::array<vk::WriteDescriptorSet, bindings.size()> writes{};
        for (std::size_t i = 0; i < images.size(); ++i) {
            infos[i] = {.imageView = *images[i].view, .imageLayout = i < 3 ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
            writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                         .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
        }
        writes[4] = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                     .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &cb};
        writes[5] = {.dstSet = set, .dstBinding = 320, .descriptorCount = 1,
                     .descriptorType = Descriptor::eSampler, .pImageInfo = &linear_clamp};
        device.updateDescriptorSets(writes, {});
        const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (std::size_t i = 0; i < 2; ++i) {
            const auto image = *images[i].image;
            transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                       Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
            const vk::BufferImageCopy2 region{.bufferOffset = i * 2 * pixels * sizeof(std::uint32_t),
                .imageSubresource = layers, .imageExtent = extent};
            command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = image,
                .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
            transition(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                       Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
        }
        const auto distortion = *images[2].image;
        const auto reconstructed = *images[3].image;
        for (const auto image : {distortion, reconstructed}) {
            transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                       Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
        }
        constexpr vk::ClearColorValue no_distortion{.float32 = {}};
        constexpr vk::ClearColorValue seed{.uint32 = std::array{clear_depth, 0u, 0u, 0u}};
        command.clearColorImage(distortion, Layout::eTransferDstOptimal, no_distortion, color_range);
        command.clearColorImage(reconstructed, Layout::eTransferDstOptimal, seed, color_range);
        transition(command, distortion, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eClear, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
        transition(command, reconstructed, Layout::eTransferDstOptimal, Layout::eGeneral,
                   Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
                   Access::eShaderStorageRead | Access::eShaderStorageWrite);
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        command.dispatch(1, 1, 1);
        transition(command, reconstructed, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        constexpr vk::BufferImageCopy2 output_copy{.imageSubresource = layers, .imageExtent = extent};
        command.copyImageToBuffer2({.srcImage = reconstructed, .srcImageLayout = Layout::eTransferSrcOptimal,
            .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &output_copy});
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("FSR half-motion depth reprojection readback timed out");
        }
        std::memcpy(result.data(), readback.memory.mapMemory(0, sizeof(result)), sizeof(result));
        readback.memory.unmapMemory();
        std::array<std::uint32_t, pixels> expected{};
        expected.fill(far_depth);
        expected[center] = source_depth;
        for (const auto index : near_targets) {
            expected[index] = near_depth;
        }
        if (result != expected) {
            throw std::runtime_error(std::string("FSR half-motion depth reprojection mismatch for ") + name);
        }
        std::printf("PASS: FSR half-motion depth reprojection %s matched %u pixels\n", name, pixels);
    }
}

enum class InterpolationVectorField { game, optical_flow };

void check_interpolation_vectors_gpu(const std::filesystem::path& shader_path,
                                     const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                                     InterpolationVectorField field) {
    const bool optical_flow = field == InterpolationVectorField::optical_flow;
    constexpr std::uint32_t side = 8;
    constexpr auto pixels = side * side;
    constexpr vk::Extent3D extent{side, side, 1};
    const vk::Extent3D color_extent = optical_flow ? vk::Extent3D{8 * side, 8 * side, 1} : extent;
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{
        .robustImageAccess = optical_flow ? VK_TRUE : VK_FALSE, .synchronization2 = VK_TRUE,
    };
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info});
    const auto queue = device.getQueue(family, 0);
    const auto sampler = device.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge});
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst;
    std::array<std::uint32_t, 48> params{}; // 192-byte DX-layout cbFI
    std::fill_n(params.begin(), 4, color_extent.width); // renderSize and displaySize
    params[32 / 4] = params[36 / 4] = color_extent.width; // colorRectSize, no letterboxing
    if (optical_flow) {
        params[80 / 4] = params[84 / 4] = std::bit_cast<std::uint32_t>(1.f / color_extent.width);
        params[88 / 4] = 8; // opticalFlowBlockSize
    } else {
        params[52 / 4] = std::bit_cast<std::uint32_t>(0.5f); // view depth = 0.5 / device depth
    }
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    std::array<std::uint32_t, 2 * pixels> result{};
    const auto readback = make_buffer(physical, device, sizeof(result), vk::BufferUsageFlagBits::eTransferDst);
    std::memcpy(constants.memory.mapMemory(0, sizeof(params)), params.data(), sizeof(params));
    constants.memory.unmapMemory();

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::array game_inputs{0u, 1u, 2u, 3u, 4u};
    constexpr std::array flow_inputs{0u, 3u, 4u};
    const std::span<const std::uint32_t> input_bindings = optical_flow ? std::span<const std::uint32_t>(flow_inputs)
                                                                     : std::span<const std::uint32_t>(game_inputs);
    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    for (const auto binding : input_bindings) {
        bindings.push_back({binding, Descriptor::eSampledImage, 1, stage, nullptr});
    }
    constexpr std::array common_bindings{
        vk::DescriptorSetLayoutBinding{128, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{129, Descriptor::eStorageImage, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{256, Descriptor::eUniformBuffer, 1, stage, nullptr},
        vk::DescriptorSetLayoutBinding{320, Descriptor::eSampler, 1, stage, nullptr},
    };
    bindings.insert(bindings.end(), common_bindings.begin(), common_bindings.end());
    const std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, static_cast<std::uint32_t>(input_bindings.size())},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 2}, vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1},
        vk::DescriptorPoolSize{Descriptor::eSampler, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorBufferInfo cb{.buffer = *constants.buffer, .range = sizeof(params)};
    const vk::DescriptorImageInfo linear_clamp{.sampler = *sampler};
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    struct Case {
        const char* name;
        vk::ClearColorValue motion;
        std::uint32_t half_x, half_y;
        std::uint32_t first_written_column;
    };
    // The largest half-motion length is one pixel, so the diagonal secondary step is never reached.
    constexpr std::array game_cases{
        Case{"stationary", {.float32 = {}}, 0u, 0u, 0u},
        Case{"one-pixel translation", {.float32 = std::array{0.25f, 0.f, 0.f, 0.f}}, 0x3000u, 0u, 1u},
        Case{"signed half-pixel motion", {.float32 = std::array{0.125f, -0.125f, 0.f, 0.f}}, 0x2c00u, 0xac00u, 0u},
    };
    constexpr std::array flow_cases{
        Case{"stationary", {.int32 = {}}, 0u, 0u, side},
        Case{"one-pixel suppression", {.int32 = std::array{1, 0, 0, 0}}, 0u, 0u, side},
        Case{"sixteen-pixel translation", {.int32 = std::array{16, 0, 0, 0}}, 0x3000u, 0u, 1u},
    };
    // Both paths use primary and maximum luminance priority. The high field holds either velocity or view depth priority.
    const auto packed_priority = optical_flow ? 0xffff0000u : (0x80000000u | (511u << 21) | (31u << 16));
    const auto* mode = optical_flow ? "optical-flow vector packing" : "game-motion-vector field";
    for (const auto& [name, motion, half_x, half_y, first_written_column] : optical_flow ? flow_cases : game_cases) {
        std::vector<Image> images;
        std::vector<vk::ClearColorValue> values;
        const auto add_image = [&](vk::Extent3D size, vk::Format format, vk::ImageUsageFlags usage, vk::ClearColorValue initial) {
            images.push_back(make_image(physical, device, size, format, usage));
            values.push_back(initial);
        };
        const auto motion_format = optical_flow ? vk::Format::eR16G16Sint : vk::Format::eR32G32Sfloat;
        add_image(extent, motion_format, sampled, motion);
        if (!optical_flow) {
            add_image(extent, vk::Format::eR32Sfloat, sampled, {.float32 = std::array{0.5f, 0.f, 0.f, 0.f}});
        }
        for (int buffer = 0; buffer < 2; ++buffer) {
            add_image(color_extent, vk::Format::eR8G8B8A8Unorm, sampled, {.float32 = std::array{0.5f, 0.5f, 0.5f, 1.f}});
        }
        if (!optical_flow) {
            add_image(extent, vk::Format::eR32G32Sfloat, sampled, {.float32 = {}});
        }
        const auto first_output = images.size();
        for (int component = 0; component < 2; ++component) {
            add_image(extent, vk::Format::eR32Uint, storage, {.uint32 = {}});
        }
        std::vector<vk::DescriptorImageInfo> infos(images.size());
        std::vector<vk::WriteDescriptorSet> writes(bindings.size());
        for (std::size_t i = 0; i < images.size(); ++i) {
            infos[i] = {.imageView = *images[i].view,
                        .imageLayout = i < first_output ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
            writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                         .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
        }
        writes[images.size()] = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                                 .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &cb};
        writes.back() = {.dstSet = set, .dstBinding = 320, .descriptorCount = 1,
                         .descriptorType = Descriptor::eSampler, .pImageInfo = &linear_clamp};
        device.updateDescriptorSets(writes, {});
        const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (std::size_t i = 0; i < images.size(); ++i) {
            const auto image = *images[i].image;
            transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                       Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
            command.clearColorImage(image, Layout::eTransferDstOptimal, values[i], color_range);
            const auto access = i < first_output ? Access::eShaderSampledRead : Access::eShaderStorageRead | Access::eShaderStorageWrite;
            transition(command, image, Layout::eTransferDstOptimal, infos[i].imageLayout,
                       Stage::eClear, Access::eTransferWrite, Stage::eComputeShader, access);
        }
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        command.dispatch(1, 1, 1);
        for (std::size_t component = 0; component < 2; ++component) {
            const auto image = *images[first_output + component].image;
            transition(command, image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                       Stage::eAllCommands, Access::eShaderStorageWrite | Access::eTransferWrite,
                       Stage::eCopy, Access::eTransferRead);
            const vk::BufferImageCopy2 region{.bufferOffset = component * pixels * sizeof(std::uint32_t),
                .imageSubresource = layers, .imageExtent = extent};
            command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
                .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
        }
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error(std::string("FSR ") + mode + " readback timed out");
        }
        std::memcpy(result.data(), readback.memory.mapMemory(0, sizeof(result)), sizeof(result));
        readback.memory.unmapMemory();
        for (std::uint32_t i = 0; i < pixels; ++i) {
            const bool covered = i % side >= first_written_column;
            const auto expected_x = covered ? packed_priority | half_x : 0u;
            const auto expected_y = covered ? packed_priority | half_y : 0u;
            if (result[i] != expected_x || result[pixels + i] != expected_y) {
                throw std::runtime_error(std::string("FSR ") + mode + " mismatch for " + name +
                                         " at pixel " + std::to_string(i));
            }
        }
        std::printf("PASS: FSR %s %s matched %u packed XY pairs\n", mode, name, pixels);
    }
}

void check_interpolation_pyramid_gpu(const std::filesystem::path& shader_path,
                                     const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                                     bool output_color) {
    constexpr std::uint32_t side = 64;
    constexpr auto pixels = side * side;
    constexpr vk::Extent3D input_extent{side, side, 1};
    constexpr std::size_t active_mips = 6;
    constexpr std::uint32_t mip_texels = 1365;
    constexpr std::array mip_sides{32u, 16u, 8u, 4u, 2u, 1u, 1u, 1u, 1u, 1u, 1u, 1u};
    using HalfPixel = std::array<std::uint16_t, 4>;
    // Valid source vectors (0.25,-0.5) and (0,-0.25) average to (0.125,-0.375).
    // Both packed priorities are one. Nonzero motion on invalid samples must have zero weight.
    constexpr std::uint32_t valid_priority = 0xffff0000u;
    constexpr HalfPixel reduced_vectors{0x3000u, 0xb600u, 0x3c00u, 0x3c00u};
    constexpr HalfPixel reduced_color{0x3800u, 0u, 0x3800u, 0x3c00u};
    constexpr HalfPixel untouched{0x3800u, 0xb800u, 0u, 0x3400u};
    constexpr std::array counters_seed{0x13579bdfu, 0x2468ace0u};
    struct InputData {
        std::array<std::uint32_t, pixels> vectors_x_or_color;
        std::array<std::uint32_t, pixels> vectors_y;
        std::array<std::uint8_t, pixels> mask;
    } packed{};
    for (std::uint32_t y = 0; y < side; ++y) {
        for (std::uint32_t x = 0; x < side; ++x) {
            const auto index = y * side + x;
            if (output_color) {
                // Alternate valid red and blue, mask out green and the entire right half.
                constexpr std::array valid_colors{0x3c0u, 0x1e0u << 22};
                packed.vectors_x_or_color[index] = y % 2 == 0 ? valid_colors[x % 2] : 0x3c0u << 11;
                packed.mask[index] = y % 2 != 0 || x >= side / 2 ? 255 : 0;
            } else if (y % 2 == 0) {
                packed.vectors_x_or_color[index] = valid_priority | (x % 2 == 0 ? 0x3400u : 0u);
                packed.vectors_y[index] = valid_priority | (x % 2 == 0 ? 0xb800u : 0xb400u);
            } else {
                packed.vectors_x_or_color[index] = 0x4800u;
                packed.vectors_y[index] = 0xc800u;
            }
        }
    }
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageReadWithoutFormat = VK_TRUE,
                                               .shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    std::array<std::uint32_t, 48> params{}; // DX-layout cbFI, displaySize at byte 8
    params[2] = params[3] = side;
    params[8] = params[9] = side; // colorRectSize at byte 32
    constexpr std::array spd_params{static_cast<std::uint32_t>(active_mips), 1u, 0u, 0u};
    const auto upload = make_buffer(physical, device, sizeof(packed), vk::BufferUsageFlagBits::eTransferSrc);
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    const auto spd_constants = make_buffer(physical, device, sizeof(spd_params), vk::BufferUsageFlagBits::eUniformBuffer);
    const auto counters = make_buffer(physical, device, sizeof(counters_seed), vk::BufferUsageFlagBits::eStorageBuffer);
    std::array<HalfPixel, mip_texels + mip_sides.size() - active_mips> result{};
    const auto readback = make_buffer(physical, device, sizeof(result), vk::BufferUsageFlagBits::eTransferDst);
    const auto write = [](const Buffer& buffer, const auto& values) {
        std::memcpy(buffer.memory.mapMemory(0, sizeof(values)), values.data(), sizeof(values));
        buffer.memory.unmapMemory();
    };
    std::memcpy(upload.memory.mapMemory(0, sizeof(packed)), &packed, sizeof(packed));
    upload.memory.unmapMemory();
    write(constants, params);
    write(spd_constants, spd_params);
    write(counters, counters_seed);
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst |
                             vk::ImageUsageFlagBits::eTransferSrc;
    std::vector<Image> images;
    images.reserve(2 + mip_sides.size());
    const auto primary = output_color ? vk::Format::eB10G11R11UfloatPack32 : vk::Format::eR32Uint;
    const auto secondary = output_color ? vk::Format::eR8Unorm : vk::Format::eR32Uint;
    images.push_back(make_image(physical, device, input_extent, primary, sampled));
    images.push_back(make_image(physical, device, input_extent, secondary, sampled));
    for (const auto mip_side : mip_sides) {
        images.push_back(make_image(physical, device, {mip_side, mip_side, 1}, vk::Format::eR16G16B16A16Sfloat, storage));
    }

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    std::vector<vk::DescriptorSetLayoutBinding> bindings{
        {0, Descriptor::eSampledImage, 1, stage, nullptr}, {1, Descriptor::eSampledImage, 1, stage, nullptr},
    };
    for (std::uint32_t mip = 0; mip < mip_sides.size(); ++mip) {
        bindings.push_back({129 + mip, Descriptor::eStorageImage, 1, stage, nullptr});
    }
    bindings.push_back({128, Descriptor::eStorageBuffer, 1, stage, nullptr});
    bindings.push_back({256, Descriptor::eUniformBuffer, 1, stage, nullptr});
    bindings.push_back({257, Descriptor::eUniformBuffer, 1, stage, nullptr});
    constexpr std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, 2},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, static_cast<std::uint32_t>(mip_sides.size())},
        vk::DescriptorPoolSize{Descriptor::eStorageBuffer, 1}, vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 2}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    std::vector<vk::DescriptorImageInfo> infos(images.size());
    std::vector<vk::WriteDescriptorSet> writes(bindings.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        infos[i] = {.imageView = *images[i].view, .imageLayout = i < 2 ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
        writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                     .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
    }
    const std::array buffer_infos{
        vk::DescriptorBufferInfo{.buffer = *counters.buffer, .range = sizeof(counters_seed)},
        vk::DescriptorBufferInfo{.buffer = *constants.buffer, .range = sizeof(params)},
        vk::DescriptorBufferInfo{.buffer = *spd_constants.buffer, .range = sizeof(spd_params)},
    };
    for (std::size_t i = 0; i < buffer_infos.size(); ++i) {
        const auto slot = images.size() + i;
        writes[slot] = {.dstSet = set, .dstBinding = bindings[slot].binding, .descriptorCount = 1,
                        .descriptorType = bindings[slot].descriptorType, .pBufferInfo = &buffer_infos[i]};
    }
    device.updateDescriptorSets(writes, {});
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    constexpr vk::ClearColorValue seed{.float32 = std::array{0.5f, -0.5f, 0.f, 0.25f}};
    const std::array<vk::DeviceSize, 2> upload_offsets{offsetof(InputData, vectors_x_or_color),
        output_color ? offsetof(InputData, mask) : offsetof(InputData, vectors_y)};
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    for (std::size_t i = 0; i < images.size(); ++i) {
        const auto image = *images[i].image;
        const auto initializing = i < 2 ? Stage::eCopy : Stage::eClear;
        transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, initializing, Access::eTransferWrite);
        if (i < 2) {
            const vk::BufferImageCopy2 region{.bufferOffset = upload_offsets[i],
                .imageSubresource = layers, .imageExtent = input_extent};
            command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = image,
                .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
        } else {
            command.clearColorImage(image, Layout::eTransferDstOptimal, seed, color_range);
        }
        const auto access = i < 2 ? Access::eShaderSampledRead : Access::eShaderStorageRead | Access::eShaderStorageWrite;
        transition(command, image, Layout::eTransferDstOptimal, infos[i].imageLayout,
                   initializing, Access::eTransferWrite, Stage::eComputeShader, access);
    }
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
    command.dispatch(1, 1, 1);
    vk::DeviceSize offset = 0;
    for (std::size_t mip = 0; mip < mip_sides.size(); ++mip) {
        const auto image = *images[mip + 2].image;
        transition(command, image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eAllCommands, Access::eShaderStorageWrite | Access::eTransferWrite,
                   Stage::eCopy, Access::eTransferRead);
        const auto mip_side = mip_sides[mip];
        const vk::BufferImageCopy2 region{.bufferOffset = offset, .imageSubresource = layers,
            .imageExtent = {mip_side, mip_side, 1}};
        command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
            .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
        offset += mip_side * mip_side * sizeof(HalfPixel);
    }
    constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eComputeShader | Stage::eCopy,
        .srcAccessMask = Access::eShaderStorageWrite | Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("FSR inpainting pyramid readback timed out");
    }
    std::memcpy(result.data(), readback.memory.mapMemory(0, sizeof(result)), sizeof(result));
    readback.memory.unmapMemory();
    std::array<std::uint32_t, counters_seed.size()> counter_result{};
    std::memcpy(counter_result.data(), counters.memory.mapMemory(0, sizeof(counter_result)), sizeof(counter_result));
    counters.memory.unmapMemory();
    std::size_t index = 0;
    for (std::size_t mip = 0; mip < mip_sides.size(); ++mip) {
        const auto mip_side = mip_sides[mip];
        for (std::uint32_t texel = 0; texel < mip_side * mip_side; ++texel, ++index) {
            auto expected = untouched;
            if (mip < active_mips) {
                // The single top texel includes valid contributions from the left half.
                const bool masked = mip_side > 1 && texel % mip_side >= mip_side / 2;
                expected = output_color ? (masked ? HalfPixel{} : reduced_color) : reduced_vectors;
            }
            if (result[index] != expected) {
                throw std::runtime_error("FSR inpainting pyramid mismatch at readback pixel " + std::to_string(index));
            }
        }
    }
    if (counter_result != counters_seed) {
        throw std::runtime_error("FSR single-workgroup inpainting pyramid modified counters");
    }
    std::printf("PASS: FSR %s pyramid matched %u weighted pixels across six mips and preserved six unused views and both counters\n",
                output_color ? "output color" : "game-vector", mip_texels);
}

void check_interpolation_disocclusion_gpu(const std::filesystem::path& shader_path,
                                          const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    constexpr std::uint32_t side = 8;
    constexpr auto pixels = side * side;
    constexpr vk::Extent3D extent{side, side, 1};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    const auto sampler = device.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge});
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst;
    std::array<std::uint32_t, 48> params{}; // 192-byte DX-layout cbFI
    std::fill_n(params.begin(), 4, side);
    params[52 / 4] = std::bit_cast<std::uint32_t>(0.5f); // view depth = 0.5 / device depth
    params[56 / 4] = params[60 / 4] = std::bit_cast<std::uint32_t>(1.f);
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    using Mask = std::array<std::uint8_t, 2>;
    std::array<Mask, pixels> result{};
    const auto readback = make_buffer(physical, device, sizeof(result), vk::BufferUsageFlagBits::eTransferDst);
    std::memcpy(constants.memory.mapMemory(0, sizeof(params)), params.data(), sizeof(params));
    constants.memory.unmapMemory();

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::size_t input_count = 7;
    std::array<vk::DescriptorSetLayoutBinding, input_count + 3> bindings{};
    for (std::uint32_t i = 0; i < input_count; ++i) {
        bindings[i] = {i, Descriptor::eSampledImage, 1, stage, nullptr};
    }
    bindings[input_count] = {128, Descriptor::eStorageImage, 1, stage, nullptr};
    bindings[input_count + 1] = {256, Descriptor::eUniformBuffer, 1, stage, nullptr};
    bindings[input_count + 2] = {320, Descriptor::eSampler, 1, stage, nullptr};
    constexpr std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, input_count},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 1}, vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1},
        vk::DescriptorPoolSize{Descriptor::eSampler, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorBufferInfo cb{.buffer = *constants.buffer, .range = sizeof(params)};
    const vk::DescriptorImageInfo linear_clamp{.sampler = *sampler};
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    struct Case {
        const char* name;
        float previous_depth, current_depth;
        bool use_inpainting;
        Mask expected;
    };
    constexpr std::array cases{
        Case{"equal depths", 0.5f, 0.5f, false, {255, 255}},
        Case{"closer previous depth", 0.75f, 0.5f, false, {0, 255}},
        Case{"closer current depth", 0.5f, 0.75f, false, {255, 0}},
        Case{"inpainted motion at the edge", 0.75f, 0.5f, true, {0, 255}},
    };
    constexpr auto primary_stationary = 0xffff0000u;
    for (const auto& [name, previous_depth, current_depth, use_inpainting, expected] : cases) {
        const std::array images{
            make_image(physical, device, extent, vk::Format::eR32Uint, sampled),
            make_image(physical, device, extent, vk::Format::eR32Uint, sampled),
            make_image(physical, device, extent, vk::Format::eR32Uint, sampled),
            make_image(physical, device, extent, vk::Format::eR32Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eR32Uint, sampled),
            make_image(physical, device, {side / 2, side / 2, 1}, vk::Format::eR16G16B16A16Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eR32G32Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eR8G8Unorm, storage),
        };
        std::array<vk::DescriptorImageInfo, images.size()> infos{};
        std::array<vk::WriteDescriptorSet, bindings.size()> writes{};
        for (std::size_t i = 0; i < images.size(); ++i) {
            infos[i] = {.imageView = *images[i].view,
                        .imageLayout = i < input_count ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
            writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                         .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
        }
        writes[images.size()] = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                                  .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &cb};
        writes.back() = {.dstSet = set, .dstBinding = 320, .descriptorCount = 1,
                         .descriptorType = Descriptor::eSampler, .pImageInfo = &linear_clamp};
        device.updateDescriptorSets(writes, {});
        const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        const vk::ClearColorValue game_mv{.uint32 = std::array{use_inpainting ? 0u : primary_stationary, 0u, 0u, 0u}};
        const std::array values{
            game_mv, game_mv,
            vk::ClearColorValue{.uint32 = std::array{std::bit_cast<std::uint32_t>(previous_depth), 0u, 0u, 0u}},
            vk::ClearColorValue{.float32 = std::array{current_depth, 0.f, 0.f, 0.f}},
            vk::ClearColorValue{.uint32 = std::array{std::bit_cast<std::uint32_t>(0.5f), 0u, 0u, 0u}},
            vk::ClearColorValue{.float32 = std::array{0.25f, 0.f, 1.f, 1.f}},
            vk::ClearColorValue{.float32 = {}},
            vk::ClearColorValue{.float32 = std::array{0.5f, 0.5f, 0.f, 0.f}},
        };
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (std::size_t i = 0; i < images.size(); ++i) {
            const auto image = *images[i].image;
            transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                       Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
            command.clearColorImage(image, Layout::eTransferDstOptimal, values[i], color_range);
            transition(command, image, Layout::eTransferDstOptimal, infos[i].imageLayout,
                       Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
                       i < input_count ? Access::eShaderSampledRead : Access::eShaderStorageWrite);
        }
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        command.dispatch(1, 1, 1);
        const auto output = *images.back().image;
        transition(command, output, Layout::eGeneral, Layout::eTransferSrcOptimal,
                   Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        constexpr vk::BufferImageCopy2 region{.imageSubresource = layers, .imageExtent = extent};
        command.copyImageToBuffer2({.srcImage = output, .srcImageLayout = Layout::eTransferSrcOptimal,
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
            throw std::runtime_error("FSR disocclusion mask readback timed out");
        }
        std::memcpy(result.data(), readback.memory.mapMemory(0, sizeof(result)), sizeof(result));
        readback.memory.unmapMemory();
        for (std::uint32_t i = 0; i < pixels; ++i) {
            // The inpainted +0.25 half-motion doubles to +0.5 for the previous source bounds check.
            const auto oracle = use_inpainting && i % side >= side / 2 ? Mask{255, 255} : expected;
            if (result[i] != oracle) {
                throw std::runtime_error(std::string("FSR disocclusion mask mismatch for ") + name +
                                         " at pixel " + std::to_string(i));
            }
        }
        std::printf("PASS: FSR disocclusion mask %s matched %u RG8 pixels\n", name, pixels);
    }
}

void check_interpolation_main_gpu(const std::filesystem::path& shader_path,
                                  const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    constexpr std::uint32_t side = 8;
    constexpr auto pixels = side * side;
    constexpr vk::Extent3D extent{side, side, 1};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    const auto sampler = device.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge});
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst;
    std::array<std::uint32_t, 48> params{}; // 192-byte DX-layout cbFI
    std::fill_n(params.begin(), 4, side);
    params[32 / 4] = params[36 / 4] = side; // colorRectSize
    params[80 / 4] = params[84 / 4] = std::bit_cast<std::uint32_t>(1.f / side);
    params[88 / 4] = side; // opticalFlowBlockSize, one vector for the test image
    params[96 / 4] = params[100 / 4] = side; // maxRenderSize
    params[124 / 4] = side; // interpolationRectSize.y
    std::array<std::uint32_t, 2> counter_data{};
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    const auto counters = make_buffer(physical, device, sizeof(counter_data), vk::BufferUsageFlagBits::eStorageBuffer);
    std::array<std::uint32_t, pixels> color_result{};
    std::array<std::uint8_t, pixels> mask_result{};
    const auto readback = make_buffer(physical, device, sizeof(color_result) + sizeof(mask_result),
                                      vk::BufferUsageFlagBits::eTransferDst);

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::uint32_t input_count = 8;
    constexpr std::uint32_t image_count = input_count + 2;
    std::array<vk::DescriptorSetLayoutBinding, image_count + 3> bindings{};
    for (std::uint32_t i = 0; i < input_count; ++i) {
        bindings[i] = {i, Descriptor::eSampledImage, 1, stage, nullptr};
    }
    bindings[input_count] = {128, Descriptor::eStorageImage, 1, stage, nullptr};
    bindings[input_count + 1] = {129, Descriptor::eStorageImage, 1, stage, nullptr};
    bindings[image_count] = {8, Descriptor::eStorageBuffer, 1, stage, nullptr};
    bindings[image_count + 1] = {256, Descriptor::eUniformBuffer, 1, stage, nullptr};
    bindings[image_count + 2] = {320, Descriptor::eSampler, 1, stage, nullptr};
    constexpr std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, input_count},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 2}, vk::DescriptorPoolSize{Descriptor::eStorageBuffer, 1},
        vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1}, vk::DescriptorPoolSize{Descriptor::eSampler, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorBufferInfo cb{.buffer = *constants.buffer, .range = sizeof(params)};
    const vk::DescriptorBufferInfo counter_info{.buffer = *counters.buffer, .range = sizeof(counter_data)};
    const vk::DescriptorImageInfo linear_clamp{.sampler = *sampler};
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    // B10G11R11 packs blue into bits 22–31 and red into bits 0–10.
    constexpr std::uint32_t previous = 0x3c0u;
    constexpr std::uint32_t current = 0x1e0u << 22;
    constexpr std::uint32_t midpoint = (0x1c0u << 22) | 0x380u;
    struct Case {
        const char* name;
        std::uint32_t frame, rectangle_width;
        float previous_valid, current_valid;
        std::uint32_t expected_color;
        std::uint8_t expected_mask;
    };
    constexpr std::array cases{
        Case{"reset copies current", 0, side, 0.f, 0.f, current, 0},
        Case{"stationary midpoint", 1, side, 1.f, 1.f, midpoint, 0},
        Case{"previous only", 1, side, 1.f, 0.f, previous, 0},
        Case{"current only", 1, side, 0.f, 1.f, current, 0},
        Case{"bilateral rejection", 1, side, 0.f, 0.f, midpoint, 255},
        Case{"outside rectangle copies current", 1, side / 2, 1.f, 1.f, midpoint, 0},
    };
    constexpr vk::ClearColorValue primary_stationary{.uint32 = std::array{0xffff0000u, 0u, 0u, 0u}};
    constexpr vk::ClearColorValue zero_vector{.uint32 = {}};
    for (const auto& [name, frame, rectangle_width, previous_valid, current_valid, expected_color, expected_mask] : cases) {
        params[120 / 4] = rectangle_width;
        counter_data[1] = frame;
        std::memcpy(constants.memory.mapMemory(0, sizeof(params)), params.data(), sizeof(params));
        constants.memory.unmapMemory();
        std::memcpy(counters.memory.mapMemory(0, sizeof(counter_data)), counter_data.data(), sizeof(counter_data));
        counters.memory.unmapMemory();
        const std::array images{
            make_image(physical, device, extent, vk::Format::eR32Uint, sampled),
            make_image(physical, device, extent, vk::Format::eR32Uint, sampled),
            make_image(physical, device, {1, 1, 1}, vk::Format::eR32Uint, sampled),
            make_image(physical, device, {1, 1, 1}, vk::Format::eR32Uint, sampled),
            make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled),
            make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled),
            make_image(physical, device, extent, vk::Format::eR8G8Unorm, sampled),
            make_image(physical, device, {side / 2, side / 2, 1}, vk::Format::eR16G16B16A16Sfloat, sampled),
            make_image(physical, device, extent, vk::Format::eB10G11R11UfloatPack32, storage),
            make_image(physical, device, extent, vk::Format::eR8Unorm, storage),
        };
        std::array<vk::DescriptorImageInfo, image_count> infos{};
        std::array<vk::WriteDescriptorSet, bindings.size()> writes{};
        for (std::size_t i = 0; i < images.size(); ++i) {
            infos[i] = {.imageView = *images[i].view,
                        .imageLayout = i < input_count ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
            writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                         .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
        }
        writes[image_count] = {.dstSet = set, .dstBinding = 8, .descriptorCount = 1,
                               .descriptorType = Descriptor::eStorageBuffer, .pBufferInfo = &counter_info};
        writes[image_count + 1] = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                                   .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &cb};
        writes.back() = {.dstSet = set, .dstBinding = 320, .descriptorCount = 1,
                         .descriptorType = Descriptor::eSampler, .pImageInfo = &linear_clamp};
        device.updateDescriptorSets(writes, {});
        const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        const std::array values{
            primary_stationary, primary_stationary, zero_vector, zero_vector,
            vk::ClearColorValue{.float32 = std::array{1.f, 0.f, 0.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{0.f, 0.f, 1.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{previous_valid, current_valid, 0.f, 0.f}},
            vk::ClearColorValue{.float32 = {}},
            vk::ClearColorValue{.float32 = std::array{0.f, 1.f, 0.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{0.5f, 0.f, 0.f, 0.f}},
        };
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (std::size_t i = 0; i < images.size(); ++i) {
            const auto image = *images[i].image;
            transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                       Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
            command.clearColorImage(image, Layout::eTransferDstOptimal, values[i], color_range);
            transition(command, image, Layout::eTransferDstOptimal, infos[i].imageLayout,
                       Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
                       i < input_count ? Access::eShaderSampledRead : Access::eShaderStorageWrite);
        }
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        command.dispatch(1, 1, 1);
        for (std::size_t i = input_count; i < images.size(); ++i) {
            const auto image = *images[i].image;
            transition(command, image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                       Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
            const vk::BufferImageCopy2 region{.bufferOffset = i == input_count ? 0 : sizeof(color_result),
                                               .imageSubresource = layers, .imageExtent = extent};
            command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
                .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
        }
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("FSR main interpolation readback timed out");
        }
        const auto* mapped = static_cast<const std::byte*>(readback.memory.mapMemory(0, sizeof(color_result) + sizeof(mask_result)));
        std::memcpy(color_result.data(), mapped, sizeof(color_result));
        std::memcpy(mask_result.data(), mapped + sizeof(color_result), sizeof(mask_result));
        readback.memory.unmapMemory();
        for (std::uint32_t i = 0; i < pixels; ++i) {
            const auto rgb = i % side < rectangle_width ? expected_color : current;
            if (color_result[i] != rgb || mask_result[i] != expected_mask) {
                throw std::runtime_error(std::string("FSR main interpolation mismatch for ") + name +
                                         " at pixel " + std::to_string(i));
            }
        }
        std::printf("PASS: FSR main interpolation %s matched %u B10G11R11 and R8 mask pixels\n", name, pixels);
    }
}

void check_interpolation_final_gpu(const std::filesystem::path& shader_path,
                                  const vk::raii::PhysicalDevice& physical, std::uint32_t family, bool aspect) {
    const std::uint32_t width = aspect ? 143u : 8u;
    const std::uint32_t height = aspect ? 97u : 8u;
    const auto pixels = width * height;
    const vk::Extent3D extent{width, height, 1};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.robustImageAccess = aspect, .synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageReadWithoutFormat = VK_TRUE,
                                               .shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto storage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst;
    std::array<std::uint32_t, 48> params{}; // 192-byte DX-layout cbFI
    params[0] = params[2] = width;
    params[1] = params[3] = height;
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    std::vector<std::uint32_t> color_result(pixels);
    std::vector<std::uint8_t> mask_result(pixels);
    const auto color_bytes = pixels * sizeof(std::uint32_t);
    const auto mask_bytes = pixels * sizeof(std::uint8_t);
    const auto readback = make_buffer(physical, device, color_bytes + mask_bytes,
                                      vk::BufferUsageFlagBits::eTransferDst);

    using Descriptor = vk::DescriptorType;
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    constexpr std::uint32_t input_count = 4;
    constexpr std::uint32_t image_count = input_count + 2;
    std::array<vk::DescriptorSetLayoutBinding, image_count + 1> bindings{};
    for (std::uint32_t i = 0; i < input_count; ++i) {
        bindings[i] = {i, Descriptor::eSampledImage, 1, stage, nullptr};
    }
    bindings[input_count] = {128, Descriptor::eStorageImage, 1, stage, nullptr};
    bindings[input_count + 1] = {129, Descriptor::eStorageImage, 1, stage, nullptr};
    bindings[image_count] = {256, Descriptor::eUniformBuffer, 1, stage, nullptr};
    constexpr std::array sizes{vk::DescriptorPoolSize{Descriptor::eSampledImage, input_count},
        vk::DescriptorPoolSize{Descriptor::eStorageImage, 2}, vk::DescriptorPoolSize{Descriptor::eUniformBuffer, 1}};
    const auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                           .pBindings = bindings.data()});
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    const auto set = *sets.front();
    const vk::DescriptorBufferInfo cb{.buffer = *constants.buffer, .range = sizeof(params)};
    const auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(shader_path));
    const auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    constexpr std::uint32_t red = 0x3c0u;
    constexpr std::uint32_t green = 0x3c0u << 11;
    constexpr std::uint32_t blue = 0x1e0u << 22;
    const auto pyramid_levels = static_cast<std::uint32_t>(std::bit_width(std::max(width, height)) - 1);
    const vk::ImageSubresourceRange pyramid_range{vk::ImageAspectFlagBits::eColor, 0, pyramid_levels, 0, 1};
    struct Case {
        const char* name;
        float hole;
        bool hudless;
        bool present_has_hud;
        std::uint32_t expected_color;
        std::uint8_t expected_mask;
        bool odd_aspect{}, root_only{};
    };
    constexpr std::array cases{
        Case{"valid interpolated pixels are untouched", 0.f, false, false, blue, 0},
        Case{"fully masked pixels use the pyramid", 1.f, false, false, green, 255},
        Case{"attached HUD composites from present backbuffer", 0.f, true, true, red, 255},
        Case{"identical HUDless and present keep interpolation", 0.f, true, false, blue, 0},
        Case{"143x97 one-pixel root supplies missing short-axis mip", 1.f, false, false, 0x380u << 11, 255, true, true},
        Case{"143x97 zero pyramid weight leaves provisional color and mask", 128.f / 255.f, false, false, 0x1c0u << 22, 128, true, false},
    };
    for (const auto& [name, hole, hudless, present_has_hud, expected_color, expected_mask, odd_aspect, root_only] : cases) {
        if (odd_aspect != aspect) {
            continue;
        }
        params[68 / 4] = hudless ? 1u : 0u; // HUDLessAttachedFactor
        std::memcpy(constants.memory.mapMemory(0, sizeof(params)), params.data(), sizeof(params));
        constants.memory.unmapMemory();
        const std::array images{
            make_image(physical, device, {1, 1, 1}, vk::Format::eR32Uint, sampled),
            make_image(physical, device, {width / 2, height / 2, 1}, vk::Format::eR16G16B16A16Sfloat, sampled, pyramid_levels),
            make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled),
            make_image(physical, device, extent, vk::Format::eR8G8B8A8Unorm, sampled),
            make_image(physical, device, extent, vk::Format::eB10G11R11UfloatPack32, storage),
            make_image(physical, device, extent, vk::Format::eR8Unorm, storage),
        };
        std::array<vk::DescriptorImageInfo, image_count> infos{};
        std::array<vk::WriteDescriptorSet, bindings.size()> writes{};
        for (std::size_t i = 0; i < images.size(); ++i) {
            infos[i] = {.imageView = *images[i].view,
                        .imageLayout = i < input_count ? Layout::eShaderReadOnlyOptimal : Layout::eGeneral};
            writes[i] = {.dstSet = set, .dstBinding = bindings[i].binding, .descriptorCount = 1,
                         .descriptorType = bindings[i].descriptorType, .pImageInfo = &infos[i]};
        }
        writes[image_count] = {.dstSet = set, .dstBinding = 256, .descriptorCount = 1,
                               .descriptorType = Descriptor::eUniformBuffer, .pBufferInfo = &cb};
        device.updateDescriptorSets(writes, {});
        const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        const std::array values{
            vk::ClearColorValue{.uint32 = {}},
            vk::ClearColorValue{.float32 = std::array{0.f, 1.f, 0.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{present_has_hud ? 1.f : 0.f, 0.f, 0.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{0.f, 0.f, 0.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{0.f, 0.f, aspect ? 0.5f : 1.f, 1.f}},
            vk::ClearColorValue{.float32 = std::array{hole, 0.f, 0.f, 0.f}},
        };
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (std::size_t i = 0; i < images.size(); ++i) {
            const auto image = *images[i].image;
            const auto range = i == 1 ? pyramid_range : color_range;
            transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                       Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite, range);
            if (i == 1 && aspect) {
                const vk::ImageSubresourceRange lower{vk::ImageAspectFlagBits::eColor, 0, pyramid_levels - 1, 0, 1};
                const vk::ImageSubresourceRange root{vk::ImageAspectFlagBits::eColor, pyramid_levels - 1, 1, 0, 1};
                const vk::ClearColorValue zero{.float32 = {}};
                command.clearColorImage(image, Layout::eTransferDstOptimal, zero, lower);
                // Place green strictly inside the packed 0.5 bin, avoiding a one-code difference from rounding at 1.0.
                constexpr vk::ClearColorValue root_color{.float32 = std::array{0.f, 0.501953125f, 0.f, 1.f}};
                command.clearColorImage(image, Layout::eTransferDstOptimal, root_only ? root_color : zero, root);
            } else {
                command.clearColorImage(image, Layout::eTransferDstOptimal, values[i], range);
            }
            transition(command, image, Layout::eTransferDstOptimal, infos[i].imageLayout,
                       Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
                       i < input_count ? Access::eShaderSampledRead : Access::eShaderStorageRead | Access::eShaderStorageWrite,
                       range);
        }
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, set, {});
        command.dispatch((width + 7) / 8, (height + 7) / 8, 1);
        for (std::size_t i = input_count; i < images.size(); ++i) {
            const auto image = *images[i].image;
            transition(command, image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                       Stage::eAllCommands, Access::eTransferWrite | Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
            const vk::BufferImageCopy2 region{.bufferOffset = i == input_count ? 0 : color_bytes,
                                               .imageSubresource = layers, .imageExtent = extent};
            command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
                .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &region});
        }
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("FSR final inpainting readback timed out");
        }
        const auto* mapped = static_cast<const std::byte*>(readback.memory.mapMemory(0, color_bytes + mask_bytes));
        std::memcpy(color_result.data(), mapped, color_bytes);
        std::memcpy(mask_result.data(), mapped + color_bytes, mask_bytes);
        readback.memory.unmapMemory();
        for (std::uint32_t i = 0; i < pixels; ++i) {
            if (color_result[i] != expected_color || mask_result[i] != expected_mask) {
                throw std::runtime_error(std::string("FSR final inpainting mismatch for ") + name +
                                         " at pixel " + std::to_string(i) + " observed color " + std::to_string(color_result[i]) +
                                         " mask " + std::to_string(mask_result[i]));
            }
        }
        std::printf("PASS: FSR final inpainting %s matched %u B10G11R11 and R8 mask pixels\n", name, pixels);
    }
}

struct InterpolationResource {
    std::uint32_t binding;
    vk::DescriptorType type;
    vk::DescriptorImageInfo image{};
    vk::DescriptorBufferInfo buffer{};
};

struct InterpolationDispatch {
    vk::raii::DescriptorSetLayout descriptor_layout;
    vk::raii::DescriptorPool pool;
    vk::raii::DescriptorSet set;
    vk::raii::PipelineLayout pipeline_layout;
    vk::raii::Pipeline pipeline;

    void record(const vk::raii::CommandBuffer& command, std::uint32_t groups_x, std::uint32_t groups_y) const {
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, *set, {});
        command.dispatch(groups_x, groups_y, 1);
    }
};

InterpolationDispatch make_interpolation_dispatch(const vk::raii::Device& device,
                                                  const std::filesystem::path& path,
                                                  std::span<const InterpolationResource> resources) {
    constexpr auto stage = vk::ShaderStageFlagBits::eCompute;
    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    std::vector<vk::DescriptorPoolSize> sizes;
    for (const auto& resource : resources) {
        bindings.push_back({resource.binding, resource.type, 1, stage, nullptr});
        const auto size = std::ranges::find(sizes, resource.type, &vk::DescriptorPoolSize::type);
        if (size == sizes.end()) {
            sizes.push_back({resource.type, 1});
        } else {
            ++size->descriptorCount;
        }
    }
    auto layout = device.createDescriptorSetLayout({.bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                    .pBindings = bindings.data()});
    auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = static_cast<std::uint32_t>(sizes.size()), .pPoolSizes = sizes.data()});
    auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout});
    std::vector<vk::WriteDescriptorSet> writes;
    for (const auto& resource : resources) {
        writes.push_back({.dstSet = *sets.front(), .dstBinding = resource.binding, .descriptorCount = 1,
            .descriptorType = resource.type, .pImageInfo = &resource.image, .pBufferInfo = &resource.buffer});
    }
    device.updateDescriptorSets(writes, {});
    auto pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*layout});
    const auto shader = create_shader_module(device, read_shader(path));
    auto pipeline = device.createComputePipeline(nullptr,
        {.stage = {.stage = stage, .module = *shader, .pName = "CS"}, .layout = *pipeline_layout});
    return {std::move(layout), std::move(pool), std::move(sets.front()), std::move(pipeline_layout), std::move(pipeline)};
}

template<std::uint32_t width, std::uint32_t height = width>
void check_interpolation_chain_gpu(const std::array<std::filesystem::path, 4>& paths,
                                   const vk::raii::PhysicalDevice& physical, std::uint32_t family, bool quadrant_colors) {
    constexpr std::uint32_t pixels = width * height;
    constexpr std::uint32_t stock_levels = 6, levels = std::bit_width(std::max(width, height)) - 1, mip_bindings = 12;
    constexpr auto tiles_x = (width + 63) / 64;
    constexpr auto tiles_y = (height + 63) / 64;
    constexpr bool partial_tiles = width % 64 != 0 || height % 64 != 0;
    constexpr vk::Extent3D extent{width, height, 1};
    constexpr auto rgb = vk::Format::eB10G11R11UfloatPack32;
    constexpr auto mask = vk::Format::eR8Unorm;
    constexpr auto rgba = vk::Format::eR8G8B8A8Unorm;
    constexpr auto pyramid_format = vk::Format::eR16G16B16A16Sfloat;
    constexpr auto vectors = vk::Format::eR32Uint;
    constexpr auto sampled = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    constexpr auto shared = sampled | vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc;
    constexpr vk::ImageSubresourceRange pyramid_range{vk::ImageAspectFlagBits::eColor, 0, levels, 0, 1};
    constexpr vk::ImageSubresourceRange stock_range{vk::ImageAspectFlagBits::eColor, 0, stock_levels, 0, 1};
    constexpr vk::ImageSubresourceRange top_range{vk::ImageAspectFlagBits::eColor, levels - 1, 1, 0, 1};
    constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    constexpr vk::ImageSubresourceRange penultimate_range{vk::ImageAspectFlagBits::eColor, levels - 2, 1, 0, 1};
    constexpr vk::ImageSubresourceLayers penultimate_layers{vk::ImageAspectFlagBits::eColor, levels - 2, 0, 1};
    constexpr vk::ImageSubresourceLayers top_layers{vk::ImageAspectFlagBits::eColor, levels - 1, 0, 1};
    constexpr std::uint32_t provisional_blue = 0x1c0u << 22;
    // Black keeps the normalized fill bit-exact despite floating-point interpolation and packed RGB rounding.
    constexpr std::array<std::uint16_t, 4> black_with_weight{0u, 0u, 0u, 0x3c00u};
    constexpr float priority = 1.f;
    const vk::DeviceQueueCreateInfo queue_info{.queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const vk::PhysicalDeviceVulkan13Features features13{.robustImageAccess = partial_tiles, .synchronization2 = VK_TRUE};
    const vk::PhysicalDeviceFeatures features{.shaderStorageImageReadWithoutFormat = VK_TRUE,
                                               .shaderStorageImageWriteWithoutFormat = VK_TRUE};
    const auto device = physical.createDevice({.pNext = &features13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features});
    const auto queue = device.getQueue(family, 0);
    const auto sampler = device.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge});
    const auto stationary_x = make_image(physical, device, extent, vectors, sampled);
    const auto stationary_y = make_image(physical, device, extent, vectors, sampled);
    const auto unused_flow = make_image(physical, device, {1, 1, 1}, vectors, sampled);
    const auto previous = make_image(physical, device, extent, rgba, sampled);
    const auto current = make_image(physical, device, extent, rgba, sampled);
    const auto occlusion = make_image(physical, device, extent, vk::Format::eR8G8Unorm, sampled);
    const auto unused_game_pyramid = make_image(physical, device, {width / 2, height / 2, 1}, pyramid_format, sampled);
    const auto output = make_image(physical, device, extent, rgb, shared);
    const auto hole_mask = make_image(physical, device, extent, mask, shared);
    const auto pyramid = make_image(physical, device, {width / 2, height / 2, 1}, pyramid_format, shared, levels);
    std::vector<vk::raii::ImageView> mip_views;
    for (std::uint32_t level = 0; level < levels; ++level) {
        mip_views.push_back(device.createImageView({.image = *pyramid.image, .viewType = vk::ImageViewType::e2D,
            .format = pyramid_format, .subresourceRange = {vk::ImageAspectFlagBits::eColor, level, 1, 0, 1}}));
    }
    std::vector<Image> inactive_mips;
    for (std::uint32_t level = levels; level < mip_bindings; ++level) {
        inactive_mips.push_back(make_image(physical, device, {1, 1, 1}, pyramid_format, vk::ImageUsageFlagBits::eStorage));
    }
    std::array<std::uint32_t, 48> params{};
    params[0] = params[2] = params[8] = params[24] = params[30] = width;
    params[1] = params[3] = params[9] = params[25] = params[31] = height;
    params[20] = std::bit_cast<std::uint32_t>(1.f / width);
    params[21] = std::bit_cast<std::uint32_t>(1.f / height);
    params[22] = std::max(width, height); // opticalFlowBlockSize, one input vector covers the display
    // Six stock mips stop before the inter-workgroup counter path. Coarser mips get separate dispatches.
    constexpr std::array spd_params{stock_levels, tiles_x * tiles_y, 0u, 0u};
    // The odd case uses reset-copy for exact colors at the visible boundary.
    constexpr std::array counter_seed{0x13579bdfu, partial_tiles ? 0u : 1u};
    using Rgba8 = std::array<std::uint8_t, 4>;
    constexpr std::array source_palette{Rgba8{255, 0, 0, 255}, Rgba8{0, 255, 0, 255}, Rgba8{0, 0, 255, 255},
                                        Rgba8{255, 255, 255, 255}, Rgba8{255, 255, 0, 255}, Rgba8{255, 0, 255, 255}};
    constexpr auto red = 0x3c0u;
    constexpr auto green = 0x3c0u << 11;
    constexpr auto blue = 0x1e0u << 22;
    constexpr std::array packed_palette{red, green, blue, red | green | blue, red | green, red | blue};
    const auto color_index = [](std::uint32_t i) {
        const auto x = i % width;
        const auto y = i / width;
        if constexpr (partial_tiles) {
            // Magenta marks the unpaired edge. Yellow marks the paired part of the final tiles.
            if (x == width - 1 || y == height - 1) {
                return 5u;
            }
            if (x >= 128 || y >= 128) {
                return 4u;
            }
            return (x >= 64 ? 1u : 0u) + (y >= 64 ? 2u : 0u);
        } else {
            return (x >= width / 2 ? 1u : 0u) + (y >= height / 2 ? 2u : 0u);
        }
    };
    std::vector<Rgba8> source_pixels(pixels);
    std::vector<std::uint8_t> occlusion_pixels(2 * pixels);
    for (std::uint32_t i = 0; i < pixels; ++i) {
        source_pixels[i] = quadrant_colors ? source_palette[color_index(i)] : Rgba8{0, 0, 0, 255};
        occlusion_pixels[2 * i] = quadrant_colors || i % width < width / 2 ? 255 : 0;
    }
    const auto aligned = [](vk::DeviceSize offset, vk::DeviceSize alignment) {
        return (offset + alignment - 1) & ~(alignment - 1);
    };
    constexpr auto occlusion_bytes = 2 * pixels * sizeof(std::uint8_t);
    constexpr auto source_bytes = pixels * sizeof(Rgba8);
    constexpr auto source_offset = aligned(occlusion_bytes, sizeof(Rgba8));
    const auto upload = make_buffer(physical, device, source_offset + source_bytes, vk::BufferUsageFlagBits::eTransferSrc);
    const auto constants = make_buffer(physical, device, sizeof(params), vk::BufferUsageFlagBits::eUniformBuffer);
    const auto spd = make_buffer(physical, device, sizeof(spd_params), vk::BufferUsageFlagBits::eUniformBuffer);
    const auto counters = make_buffer(physical, device, sizeof(counter_seed), vk::BufferUsageFlagBits::eStorageBuffer);
    constexpr vk::DeviceSize rgb_bytes = pixels * sizeof(std::uint32_t);
    constexpr vk::DeviceSize main_offset = aligned(rgb_bytes + pixels, sizeof(std::uint32_t));
    constexpr vk::DeviceSize main_mask_offset = main_offset + rgb_bytes;
    using HalfPixel = std::array<std::uint16_t, 4>;
    constexpr vk::DeviceSize top_offset = aligned(main_mask_offset + pixels, sizeof(HalfPixel));
    constexpr vk::DeviceSize penultimate_offset = top_offset + sizeof(HalfPixel);
    constexpr vk::DeviceSize partial_offset = penultimate_offset + (levels > stock_levels ? 4 * sizeof(HalfPixel) : 0);
    constexpr vk::DeviceSize readback_size = partial_offset + (partial_tiles ? sizeof(HalfPixel) : 0);
    const auto readback = make_buffer(physical, device, readback_size, vk::BufferUsageFlagBits::eTransferDst);
    const auto write = [](const Buffer& buffer, const auto& data) {
        std::memcpy(buffer.memory.mapMemory(0, sizeof(data)), data.data(), sizeof(data));
        buffer.memory.unmapMemory();
    };
    auto* upload_memory = static_cast<std::byte*>(upload.memory.mapMemory(0, source_offset + source_bytes));
    std::memcpy(upload_memory, occlusion_pixels.data(), occlusion_bytes);
    std::memcpy(upload_memory + source_offset, source_pixels.data(), source_bytes);
    upload.memory.unmapMemory();
    write(constants, params);
    write(spd, spd_params);
    write(counters, counter_seed);

    using Descriptor = vk::DescriptorType;
    const auto srv = [](std::uint32_t binding, vk::ImageView view) {
        return InterpolationResource{binding, Descriptor::eSampledImage,
            {.imageView = view, .imageLayout = Layout::eShaderReadOnlyOptimal}};
    };
    const auto uav = [](std::uint32_t binding, vk::ImageView view) {
        return InterpolationResource{binding, Descriptor::eStorageImage, {.imageView = view, .imageLayout = Layout::eGeneral}};
    };
    const InterpolationResource cb{256, Descriptor::eUniformBuffer, {}, {.buffer = *constants.buffer, .range = sizeof(params)}};
    const vk::DescriptorBufferInfo counter_buffer{.buffer = *counters.buffer, .range = sizeof(counter_seed)};
    const std::array main_resources{
        srv(0, *stationary_x.view), srv(1, *stationary_y.view), srv(2, *unused_flow.view), srv(3, *unused_flow.view), srv(4, *previous.view),
        srv(5, *current.view), srv(6, *occlusion.view), srv(7, *unused_game_pyramid.view),
        InterpolationResource{8, Descriptor::eStorageBuffer, {}, counter_buffer}, uav(128, *output.view),
        uav(129, *hole_mask.view), cb, InterpolationResource{320, Descriptor::eSampler, {.sampler = *sampler}},
    };
    std::vector pyramid_resources{srv(0, *output.view), srv(1, *hole_mask.view),
        InterpolationResource{128, Descriptor::eStorageBuffer, {}, counter_buffer}, cb,
        InterpolationResource{257, Descriptor::eUniformBuffer, {}, {.buffer = *spd.buffer, .range = sizeof(spd_params)}}};
    for (std::uint32_t level = 0; level < mip_bindings; ++level) {
        pyramid_resources.push_back(uav(129 + level, level < levels ? *mip_views[level] : *inactive_mips[level - levels].view));
    }
    const std::array final_resources{srv(0, *unused_flow.view), srv(1, *pyramid.view), srv(2, *current.view), srv(3, *current.view),
        uav(128, *output.view), uav(129, *hole_mask.view), cb};
    const auto main = make_interpolation_dispatch(device, paths[0], main_resources);
    const auto downsample = make_interpolation_dispatch(device, paths[1], pyramid_resources);
    const auto final = make_interpolation_dispatch(device, paths[2], final_resources);
    std::vector<Buffer> coarse_constants;
    std::vector<InterpolationDispatch> coarse;
    for (std::uint32_t level = stock_levels; level < levels; ++level) {
        const std::array extents{std::max(width >> level, 1u), std::max(height >> level, 1u),
                                 std::max(width >> (level + 1), 1u), std::max(height >> (level + 1), 1u)};
        coarse_constants.push_back(make_buffer(physical, device, sizeof(extents), vk::BufferUsageFlagBits::eUniformBuffer));
        const auto& constants_buffer = coarse_constants.back();
        write(constants_buffer, extents);
        const std::array resources{srv(0, *mip_views[level - 1]), uav(128, *mip_views[level]),
            InterpolationResource{256, Descriptor::eUniformBuffer, {}, {.buffer = *constants_buffer.buffer, .range = sizeof(extents)}}};
        coarse.push_back(make_interpolation_dispatch(device, paths[3], resources));
    }

    const auto command_pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *command_pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    constexpr auto compute = Stage::eComputeShader;
    constexpr auto storage_rw = Access::eShaderStorageRead | Access::eShaderStorageWrite;
    const auto clear_uint = [&](const Image& image, std::uint32_t value) {
        transition(command, *image.image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eClear, Access::eTransferWrite);
        command.clearColorImage(*image.image, Layout::eTransferDstOptimal, vk::ClearColorValue{.uint32 = std::array{value, 0u, 0u, 0u}}, color_range);
        transition(command, *image.image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eClear, Access::eTransferWrite, compute, Access::eShaderSampledRead);
    };
    clear_uint(stationary_x, 0xffff0000u);
    clear_uint(stationary_y, 0xffff0000u);
    clear_uint(unused_flow, 0u);

    clear_input(command, *unused_game_pyramid.image, {});
    const auto upload_sampled = [&](vk::Image image, vk::DeviceSize offset) {
        transition(command, image, Layout::eUndefined, Layout::eTransferDstOptimal,
                   Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
        const vk::BufferImageCopy2 upload_region{.bufferOffset = offset, .imageSubresource = layers, .imageExtent = extent};
        command.copyBufferToImage2({.srcBuffer = *upload.buffer, .dstImage = image,
            .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &upload_region});
        transition(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eCopy, Access::eTransferWrite, compute, Access::eShaderSampledRead);
    };
    upload_sampled(*occlusion.image, 0);
    if constexpr (partial_tiles) {
        clear_input(command, *previous.image, {});
        upload_sampled(*current.image, source_offset);
    } else {
        clear_input(command, *current.image, {0.f, 0.f, 1.f, 1.f});
        upload_sampled(*previous.image, source_offset);
    }
    for (const auto image : {*output.image, *hole_mask.image}) {
        transition(command, image, Layout::eUndefined, Layout::eGeneral,
                   Stage::eNone, Access::eNone, compute, Access::eShaderStorageWrite);
    }
    transition(command, *pyramid.image, Layout::eUndefined, Layout::eGeneral,
               Stage::eNone, Access::eNone, compute, storage_rw, pyramid_range);
    for (const auto& image : inactive_mips) {
        transition(command, *image.image, Layout::eUndefined, Layout::eGeneral,
                   Stage::eNone, Access::eNone, compute, storage_rw);
    }
    const auto copy_result = [&](vk::Image image, Layout layout, vk::ImageSubresourceRange range,
                                 vk::ImageSubresourceLayers copy_layers, vk::Extent3D copy_extent, vk::DeviceSize offset, vk::Offset3D image_offset = {}) {
        transition(command, image, layout, Layout::eTransferSrcOptimal, compute,
                   Access::eShaderStorageWrite | Access::eShaderSampledRead, Stage::eCopy, Access::eTransferRead, range);
        const vk::BufferImageCopy2 copy{.bufferOffset = offset, .imageSubresource = copy_layers, .imageOffset = image_offset, .imageExtent = copy_extent};
        command.copyImageToBuffer2({.srcImage = image, .srcImageLayout = Layout::eTransferSrcOptimal,
            .dstBuffer = *readback.buffer, .regionCount = 1, .pRegions = &copy});
    };
    main.record(command, (width + 7) / 8, (height + 7) / 8);
    copy_result(*output.image, Layout::eGeneral, color_range, layers, extent, main_offset);
    copy_result(*hole_mask.image, Layout::eGeneral, color_range, layers, extent, main_mask_offset);
    for (const auto image : {*output.image, *hole_mask.image}) {
        transition(command, image, Layout::eTransferSrcOptimal, Layout::eShaderReadOnlyOptimal,
                   Stage::eCopy, Access::eTransferRead, compute, Access::eShaderSampledRead);
    }
    const vk::BufferMemoryBarrier2 counter_barrier{.srcStageMask = compute, .srcAccessMask = Access::eShaderStorageRead,
        .dstStageMask = compute, .dstAccessMask = storage_rw, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = *counters.buffer, .size = sizeof(counter_seed)};
    command.pipelineBarrier2({.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &counter_barrier});
    downsample.record(command, tiles_x, tiles_y);
    for (const auto image : {*output.image, *hole_mask.image}) {
        transition(command, image, Layout::eShaderReadOnlyOptimal, Layout::eGeneral,
                   compute, Access::eShaderSampledRead | Access::eShaderStorageWrite, compute, storage_rw);
    }
    transition(command, *pyramid.image, Layout::eGeneral, Layout::eShaderReadOnlyOptimal,
               compute, Access::eShaderStorageWrite, compute, Access::eShaderSampledRead, stock_range);
    for (std::uint32_t level = stock_levels; level < levels; ++level) {
        const auto mip_width = std::max(width >> (level + 1), 1u);
        const auto mip_height = std::max(height >> (level + 1), 1u);
        coarse[level - stock_levels].record(command, (mip_width + 7) / 8, (mip_height + 7) / 8);
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, level, 1, 0, 1};
        transition(command, *pyramid.image, Layout::eGeneral, Layout::eShaderReadOnlyOptimal,
                   compute, Access::eShaderStorageWrite, compute, Access::eShaderSampledRead, range);
    }
    final.record(command, (width + 7) / 8, (height + 7) / 8);

    copy_result(*output.image, Layout::eGeneral, color_range, layers, extent, 0);
    copy_result(*hole_mask.image, Layout::eGeneral, color_range, layers, extent, rgb_bytes);
    copy_result(*pyramid.image, Layout::eShaderReadOnlyOptimal, top_range, top_layers, {1, 1, 1}, top_offset);
    if constexpr (levels > stock_levels) {
        copy_result(*pyramid.image, Layout::eShaderReadOnlyOptimal, penultimate_range, penultimate_layers,
                    {2, 2, 1}, penultimate_offset);
    }
    if constexpr (partial_tiles) {
        copy_result(*pyramid.image, Layout::eShaderReadOnlyOptimal, color_range, layers, {1, 1, 1}, partial_offset, {64, 0, 0});
    }
    constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy | compute,
        .srcAccessMask = Access::eTransferWrite | Access::eShaderStorageWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("FSR frame-interpolation chain readback timed out");
    }
    std::vector<std::uint32_t> colors(pixels), provisional_colors(pixels);
    std::vector<std::uint8_t> masks(pixels), provisional_masks(pixels);
    HalfPixel top{}, partial{};
    std::array<std::uint32_t, 2> counter_result{};
    const auto* mapped = static_cast<const std::byte*>(readback.memory.mapMemory(0, readback_size));
    std::memcpy(colors.data(), mapped, rgb_bytes);
    std::memcpy(masks.data(), mapped + rgb_bytes, pixels);
    std::memcpy(provisional_colors.data(), mapped + main_offset, rgb_bytes);
    std::memcpy(provisional_masks.data(), mapped + main_mask_offset, pixels);
    std::memcpy(top.data(), mapped + top_offset, sizeof(top));
    std::array<HalfPixel, 4> penultimate{};
    if constexpr (levels > stock_levels) {
        std::memcpy(penultimate.data(), mapped + penultimate_offset, sizeof(penultimate));
    }
    if constexpr (partial_tiles) {
        std::memcpy(partial.data(), mapped + partial_offset, sizeof(partial));
    }
    readback.memory.unmapMemory();
    std::memcpy(counter_result.data(), counters.memory.mapMemory(0, sizeof(counter_result)), sizeof(counter_result));
    counters.memory.unmapMemory();

    constexpr HalfPixel expected_average{0x3800u, 0x3800u, 0x3800u, 0x3c00u};
    if (top != (quadrant_colors ? expected_average : black_with_weight) || counter_result != counter_seed) {
        throw std::runtime_error("FSR interpolation chain top mip or counter mismatch");
    }
    if constexpr (levels > stock_levels) {
        constexpr std::array color_tiles{HalfPixel{0x3c00u, 0u, 0u, 0x3c00u}, HalfPixel{0u, 0x3c00u, 0u, 0x3c00u},
                                         HalfPixel{0u, 0u, 0x3c00u, 0x3c00u}, HalfPixel{0x3c00u, 0x3c00u, 0x3c00u, 0x3c00u}};
        constexpr std::array hole_tiles{black_with_weight, HalfPixel{}, black_with_weight, HalfPixel{}};
        if (penultimate != (quadrant_colors ? color_tiles : hole_tiles)) {
            throw std::runtime_error("FSR interpolation chain penultimate mip mismatch");
        }
    }
    if constexpr (partial_tiles) {
        constexpr HalfPixel yellow{0x3c00u, 0x3c00u, 0u, 0x3c00u};
        if (partial != yellow) {
            throw std::runtime_error("FSR odd edge mip0 lost the valid partial tile contribution");
        }
    }
    for (std::uint32_t i = 0; i < pixels; ++i) {
        const bool inpainted = !quadrant_colors && i % width >= width / 2;
        const auto expected_mask = inpainted ? 255 : 0;
        const auto expected_rgb = quadrant_colors ? packed_palette[color_index(i)] : 0u;
        if (provisional_colors[i] != (inpainted ? provisional_blue : expected_rgb) || colors[i] != expected_rgb ||
            provisional_masks[i] != expected_mask || masks[i] != expected_mask) {
            throw std::runtime_error("FSR interpolation chain mismatch at pixel " + std::to_string(i) +
                " main color " + std::to_string(provisional_colors[i]) + " main mask " + std::to_string(provisional_masks[i]) +
                " final color " + std::to_string(colors[i]) + " final mask " + std::to_string(masks[i]));
        }
    }
    if constexpr (partial_tiles) {
        std::printf("PASS: FSR %ux%u odd chain verified %u main/final RGB/R8 pixels, partial mip0, penultimate and root mips, and both counters\n",
                    width, height, pixels);
    } else if constexpr (levels > stock_levels) {
        std::printf("PASS: FSR portable %ux%u %s matched %u provisional and final RGB/R8 pixels, penultimate and top mips, and both counters\n",
                    width, height, quadrant_colors ? "four-color tiles" : "cross-tile holes", pixels);
    } else {
        std::printf("PASS: FSR interpolation chain verified %u provisional and final RGB/R8 pixels and exact RGBA16F top mip\n", pixels);
    }
}

bool run_interpolation_chain(const std::array<std::filesystem::path, 4>& paths, VulkanValidationLog& validation,
                             bool odd_extent) {
    VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (!adapter || !(physical.getQueueFamilyProperties()[adapter->queue_family].queueFlags & vk::QueueFlagBits::eCompute)) {
            continue;
        }
        const auto feature_chain = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
        const auto features = feature_chain.get<vk::PhysicalDeviceFeatures2>().features;
        const auto properties = physical.getProperties();
        const auto limits = properties.limits;
        constexpr auto storage_formatless = vk::FormatFeatureFlagBits2::eSampledImage | vk::FormatFeatureFlagBits2::eStorageImage |
            vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat | vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat;
        const auto supports_storage = [&](vk::Format format) {
            const auto format_features = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(format)
                .get<vk::FormatProperties3>().optimalTilingFeatures;
            return (format_features & storage_formatless) == storage_formatless;
        };
        constexpr auto filterable = vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        const auto occlusion = physical.getFormatProperties(vk::Format::eR8G8Unorm).optimalTilingFeatures;
        if (properties.apiVersion < VK_API_VERSION_1_3 || !feature_chain.get<vk::PhysicalDeviceVulkan13Features>().synchronization2 ||
            (odd_extent && !feature_chain.get<vk::PhysicalDeviceVulkan13Features>().robustImageAccess) ||
            !features.shaderStorageImageReadWithoutFormat || !features.shaderStorageImageWriteWithoutFormat ||
            limits.maxPerStageDescriptorStorageImages < 12 || limits.maxDescriptorSetStorageImages < 12 ||
            limits.maxComputeWorkGroupInvocations < 256 || limits.maxComputeWorkGroupSize[0] < 256 ||
            limits.maxComputeSharedMemorySize < 4100 || (occlusion & filterable) != filterable ||
            !supports_storage(vk::Format::eB10G11R11UfloatPack32) || !supports_storage(vk::Format::eR8Unorm) ||
            !supports_storage(vk::Format::eR16G16B16A16Sfloat)) {
            continue;
        }
        if (odd_extent) {
            check_interpolation_chain_gpu<145, 131>(paths, physical, adapter->queue_family, true);
        } else if (paths.back().empty()) {
            check_interpolation_chain_gpu<64>(paths, physical, adapter->queue_family, false);
        } else {
            check_interpolation_chain_gpu<128>(paths, physical, adapter->queue_family, false);
            check_interpolation_chain_gpu<128>(paths, physical, adapter->queue_family, true);
            check_interpolation_chain_gpu<256>(paths, physical, adapter->queue_family, false);
            check_interpolation_chain_gpu<256>(paths, physical, adapter->queue_family, true);
        }
        return true;
    }
    return false;
}

bool run(const std::filesystem::path& shader, VulkanValidationLog& validation, bool luma, bool pyramid,
         bool histogram, bool divergence, bool flow_v5, bool filter_v5, bool scale_v5, bool interpolation_setup,
         bool interpolation_reconstruct, bool interpolation_previous_depth, bool interpolation_game_vectors,
         bool interpolation_game_pyramid, bool interpolation_flow_vectors, bool interpolation_disocclusion,
         bool interpolation_main, bool interpolation_output_pyramid, bool interpolation_final, bool aspect_final) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (!adapter || !(physical.getQueueFamilyProperties()[adapter->queue_family].queueFlags &
                          vk::QueueFlagBits::eCompute)) {
            continue;
        }
        if (interpolation_main || interpolation_final) {
            const auto color = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(
                vk::Format::eB10G11R11UfloatPack32).get<vk::FormatProperties3>().optimalTilingFeatures;
            const auto mask = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(
                vk::Format::eR8Unorm).get<vk::FormatProperties3>().optimalTilingFeatures;
            const auto features = physical.getFeatures();
            constexpr auto formatless_storage = vk::FormatFeatureFlagBits2::eStorageImage |
                                                vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat;
            const auto required = interpolation_final ? formatless_storage | vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat
                                                      : formatless_storage;
            if (!features.shaderStorageImageWriteWithoutFormat || (color & required) != required ||
                (mask & required) != required) {
                continue;
            }
            if (interpolation_final) {
                const auto pyramid_format = physical.getFormatProperties(vk::Format::eR16G16B16A16Sfloat).optimalTilingFeatures;
                if (!features.shaderStorageImageReadWithoutFormat || !(pyramid_format & vk::FormatFeatureFlagBits::eSampledImage)) {
                    continue;
                }
                if (aspect_final && !physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>()
                        .get<vk::PhysicalDeviceVulkan13Features>().robustImageAccess) {
                    continue;
                }
                check_interpolation_final_gpu(shader, physical, adapter->queue_family, aspect_final);
            } else {
                const auto disocclusion = physical.getFormatProperties(vk::Format::eR8G8Unorm).optimalTilingFeatures;
                if (!(disocclusion & vk::FormatFeatureFlagBits::eSampledImageFilterLinear)) {
                    continue;
                }
                check_interpolation_main_gpu(shader, physical, adapter->queue_family);
            }
            return true;
        }
        if (interpolation_disocclusion) {
            const auto mask = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(vk::Format::eR8G8Unorm);
            const auto vectors = physical.getFormatProperties(vk::Format::eR32G32Sfloat).optimalTilingFeatures;
            constexpr auto filterable = vk::FormatFeatureFlagBits::eSampledImage |
                                        vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
            if (!physical.getFeatures().shaderStorageImageWriteWithoutFormat ||
                !(mask.get<vk::FormatProperties3>().optimalTilingFeatures & vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat) ||
                (vectors & filterable) != filterable) {
                continue;
            }
            check_interpolation_disocclusion_gpu(shader, physical, adapter->queue_family);
            return true;
        }
        if (interpolation_game_pyramid || interpolation_output_pyramid) {
            const auto features = physical.getFeatures();
            const auto limits = physical.getProperties().limits;
            const auto primary = interpolation_output_pyramid ? vk::Format::eB10G11R11UfloatPack32 : vk::Format::eR32Uint;
            const auto secondary = interpolation_output_pyramid ? vk::Format::eR8Unorm : vk::Format::eR32Uint;
            const auto input = physical.getFormatProperties(primary).optimalTilingFeatures &
                               physical.getFormatProperties(secondary).optimalTilingFeatures;
            const auto output = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(
                vk::Format::eR16G16B16A16Sfloat).get<vk::FormatProperties3>().optimalTilingFeatures;
            constexpr auto required = vk::FormatFeatureFlagBits2::eStorageImage |
                vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat | vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat;
            if (!features.shaderStorageImageReadWithoutFormat || !features.shaderStorageImageWriteWithoutFormat ||
                limits.maxPerStageDescriptorStorageImages < 12 || limits.maxDescriptorSetStorageImages < 12 ||
                limits.maxComputeWorkGroupInvocations < 256 || limits.maxComputeWorkGroupSize[0] < 256 ||
                limits.maxComputeSharedMemorySize < 4100 || !(input & vk::FormatFeatureFlagBits::eSampledImage) ||
                (output & required) != required) {
                continue;
            }
            check_interpolation_pyramid_gpu(shader, physical, adapter->queue_family, interpolation_output_pyramid);
            return true;
        }
        if (interpolation_game_vectors || interpolation_flow_vectors) {
            const auto depth = physical.getFormatProperties(vk::Format::eR32Sfloat).optimalTilingFeatures;
            const auto vector_format = interpolation_flow_vectors ? vk::Format::eR16G16Sint : vk::Format::eR32G32Sfloat;
            const auto vectors = physical.getFormatProperties(vector_format).optimalTilingFeatures;
            const auto color = physical.getFormatProperties(vk::Format::eR8G8B8A8Unorm).optimalTilingFeatures;
            const auto field = physical.getFormatProperties(vk::Format::eR32Uint).optimalTilingFeatures;
            constexpr auto sampled = vk::FormatFeatureFlagBits::eSampledImage;
            constexpr auto filterable = sampled | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
            const auto vector_usage = interpolation_flow_vectors ? vk::FormatFeatureFlags(sampled) : filterable;
            const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
            if ((!interpolation_flow_vectors && !(depth & sampled)) || (vectors & vector_usage) != vector_usage ||
                (color & filterable) != filterable || !(field & vk::FormatFeatureFlagBits::eStorageImageAtomic) ||
                (interpolation_flow_vectors && !features.get<vk::PhysicalDeviceVulkan13Features>().robustImageAccess)) {
                continue;
            }
            check_interpolation_vectors_gpu(shader, physical, adapter->queue_family,
                interpolation_flow_vectors ? InterpolationVectorField::optical_flow : InterpolationVectorField::game);
            return true;
        }
        if (interpolation_previous_depth) {
            const auto depth = physical.getFormatProperties(vk::Format::eR32Sfloat).optimalTilingFeatures;
            const auto vectors = physical.getFormatProperties(vk::Format::eR32G32Sfloat).optimalTilingFeatures;
            const auto reconstructed = physical.getFormatProperties(vk::Format::eR32Uint).optimalTilingFeatures;
            constexpr auto sampled = vk::FormatFeatureFlagBits::eSampledImage;
            if (!(depth & sampled) || !(vectors & sampled) ||
                !(vectors & vk::FormatFeatureFlagBits::eSampledImageFilterLinear) ||
                !(reconstructed & vk::FormatFeatureFlagBits::eStorageImageAtomic)) {
                continue;
            }
            check_interpolation_previous_depth_gpu(shader, physical, adapter->queue_family);
            return true;
        }
        if (interpolation_reconstruct) {
            const auto enabled = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
            const auto formats = [&](vk::Format format) { return physical.getFormatProperties(format).optimalTilingFeatures; };
            constexpr auto required = vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eStorageImage;
            if (!enabled.get<vk::PhysicalDeviceVulkan13Features>().robustImageAccess ||
                !enabled.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageExtendedFormats ||
                (formats(vk::Format::eR32Sfloat) & required) != required ||
                (formats(vk::Format::eR32G32Sfloat) & required) != required ||
                !(formats(vk::Format::eR32Uint) & vk::FormatFeatureFlagBits::eStorageImageAtomic)) {
                continue;
            }
            check_interpolation_reconstruct_gpu(shader, physical, adapter->queue_family);
            return true;
        }
        if (interpolation_setup) {
            const auto scene = physical.getFormatProperties(vk::Format::eR32Uint).optimalTilingFeatures;
            const auto mask = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(vk::Format::eR8G8Unorm);
            if (!physical.getFeatures().shaderStorageImageWriteWithoutFormat ||
                !(scene & vk::FormatFeatureFlagBits::eSampledImage) ||
                !(mask.get<vk::FormatProperties3>().optimalTilingFeatures & vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat)) {
                continue;
            }
            check_interpolation_setup_gpu(shader, physical, adapter->queue_family);
            return true;
        }
        if (filter_v5) {
            const auto enabled = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
            const auto format = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(vk::Format::eR16G16Sint);
            constexpr auto required = vk::FormatFeatureFlagBits2::eSampledImage |
                                      vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat;
            if (!enabled.get<vk::PhysicalDeviceVulkan13Features>().robustImageAccess ||
                !enabled.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageWriteWithoutFormat ||
                (format.get<vk::FormatProperties3>().optimalTilingFeatures & required) != required) {
                continue;
            }
            check_filter_v5_gpu(shader, physical, adapter->queue_family);
            return true;
        }
        if (flow_v5 || scale_v5) {
            constexpr auto operations = vk::SubgroupFeatureFlagBits::eBasic | vk::SubgroupFeatureFlagBits::eArithmetic;
            const auto access = (flow_v5 ? vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat
                                         : vk::FormatFeatureFlagBits2::eSampledImage) |
                                vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat;
            const auto properties = physical.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupProperties>();
            const auto subgroup = properties.get<vk::PhysicalDeviceSubgroupProperties>();
            const auto flow_format = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(vk::Format::eR16G16Sint);
            const auto scene_format = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(vk::Format::eR32Uint);
            const auto scene_read = vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat;
            const auto luma_format = physical.getFormatProperties(vk::Format::eR8Uint).optimalTilingFeatures;
            const auto features = physical.getFeatures();
            const bool subgroup_supported = (subgroup.subgroupSize == 32 || subgroup.subgroupSize == 64) &&
                (subgroup.supportedStages & vk::ShaderStageFlagBits::eCompute) &&
                (subgroup.supportedOperations & operations) == operations;
            const auto features13 = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>()
                .get<vk::PhysicalDeviceVulkan13Features>();
            if ((flow_v5 && !subgroup_supported) || (scale_v5 && !features13.robustImageAccess) ||
                !features.shaderStorageImageReadWithoutFormat || !features.shaderStorageImageWriteWithoutFormat ||
                !(luma_format & vk::FormatFeatureFlagBits::eSampledImage) ||
                (flow_format.get<vk::FormatProperties3>().optimalTilingFeatures & access) != access ||
                !(scene_format.get<vk::FormatProperties3>().optimalTilingFeatures & scene_read)) {
                continue;
            }
            check_flow_v5_gpu(shader, physical, adapter->queue_family, false, scale_v5);
            if (flow_v5) {
                check_flow_v5_gpu(shader, physical, adapter->queue_family, true);
            }
            return true;
        }
        if (divergence) {
            const auto integer = physical.getFormatProperties(vk::Format::eR32Uint).optimalTilingFeatures;
            const auto floating = physical.getFormatProperties(vk::Format::eR32Sfloat).optimalTilingFeatures;
            if (!(integer & vk::FormatFeatureFlagBits::eStorageImageAtomic) ||
                !(floating & vk::FormatFeatureFlagBits::eStorageImage)) {
                continue;
            }
            check_divergence_gpu(shader, physical, adapter->queue_family, false);
            check_divergence_gpu(shader, physical, adapter->queue_family, true);
            return true;
        }
        if (histogram) {
            const auto input = physical.getFormatProperties(vk::Format::eR8Uint).optimalTilingFeatures;
            const auto output = physical.getFormatProperties(vk::Format::eR32Uint).optimalTilingFeatures;
            if (!(input & vk::FormatFeatureFlagBits::eSampledImage) ||
                !(output & vk::FormatFeatureFlagBits::eStorageImageAtomic)) {
                continue;
            }
            check_gpu(shader, physical, adapter->queue_family, false, true);
            return true;
        }
        if (!physical.getFeatures().shaderStorageImageWriteWithoutFormat) {
            continue;
        }
        const auto format = luma || pyramid ? vk::Format::eR8Uint : vk::Format::eR8Unorm;
        const auto formats = physical.getFormatProperties2<vk::FormatProperties2, vk::FormatProperties3>(format);
        if (!(formats.get<vk::FormatProperties3>().optimalTilingFeatures &
              vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat)) {
            continue;
        }
        if (pyramid) {
            if (!physical.getFeatures().shaderStorageImageReadWithoutFormat ||
                !(formats.get<vk::FormatProperties3>().optimalTilingFeatures &
                  vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat)) {
                continue;
            }
            check_pyramid_gpu(shader, physical, adapter->queue_family);
        } else {
            check_gpu(shader, physical, adapter->queue_family, luma, false);
        }
        return true;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const bool chain = argc == 5 && std::string_view(argv[1]) == "--framegen-interpolation-chain";
        const bool portable_chain = argc == 6 && std::string_view(argv[1]) == "--framegen-interpolation-portable-chain";
        const bool odd_chain = argc == 6 && std::string_view(argv[1]) == "--framegen-interpolation-odd-chain";
        if (chain || portable_chain || odd_chain) {
            VulkanValidationLog validation;
            const bool ran = run_interpolation_chain({argv[2], argv[3], argv[4], chain ? "" : argv[5]}, validation, odd_chain);
            validation.require_clean();
            if (!ran) {
                std::puts("SKIP: no Vulkan device with the required features for the interpolation chain");
                return 77;
            }
            return 0;
        }
        const bool luma = argc == 3 && std::string_view(argv[2]) == "--framegen-luma";
        const bool pyramid = argc == 3 && std::string_view(argv[2]) == "--framegen-pyramid";
        const bool histogram = argc == 3 && std::string_view(argv[2]) == "--framegen-histogram";
        const bool divergence = argc == 3 && std::string_view(argv[2]) == "--framegen-divergence";
        const bool flow_v5 = argc == 3 && std::string_view(argv[2]) == "--framegen-flow-v5";
        const bool filter_v5 = argc == 3 && std::string_view(argv[2]) == "--framegen-filter-v5";
        const bool scale_v5 = argc == 3 && std::string_view(argv[2]) == "--framegen-scale-v5";
        const bool interpolation_setup = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-setup";
        const bool interpolation_reconstruct = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-reconstruct";
        const bool interpolation_previous_depth = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-previous-depth";
        const bool interpolation_game_vectors = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-game-vectors";
        const bool interpolation_game_pyramid = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-game-pyramid";
        const bool interpolation_flow_vectors = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-flow-vectors";
        const bool interpolation_disocclusion = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-disocclusion";
        const bool interpolation_main = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-main";
        const bool interpolation_output_pyramid = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-output-pyramid";
        const bool aspect_final = argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-aspect-final";
        const bool interpolation_final = aspect_final || (argc == 3 && std::string_view(argv[2]) == "--framegen-interpolation-final");
        if (argc != 2 && !luma && !pyramid && !histogram && !divergence && !flow_v5 && !filter_v5 &&
            !scale_v5 && !interpolation_setup && !interpolation_reconstruct && !interpolation_previous_depth &&
            !interpolation_game_vectors && !interpolation_game_pyramid && !interpolation_flow_vectors &&
            !interpolation_disocclusion && !interpolation_main && !interpolation_output_pyramid && !interpolation_final) {
            throw std::invalid_argument("Pass a validated FSR 3.1.6 SPIR-V path and optional shader mode");
        }
        VulkanValidationLog validation;
        const auto ran = run(argv[1], validation, luma, pyramid, histogram, divergence, flow_v5, filter_v5, scale_v5,
                             interpolation_setup, interpolation_reconstruct, interpolation_previous_depth,
                             interpolation_game_vectors, interpolation_game_pyramid, interpolation_flow_vectors,
                             interpolation_disocclusion, interpolation_main, interpolation_output_pyramid, interpolation_final, aspect_final);
        validation.require_clean();
        if (!ran) {
            std::puts("SKIP: no Vulkan device with the required features for this shader mode");
            return 77;
        }
        if (scale_v5) {
            std::puts("PASS: stock FSR 3.1.6 optical-flow V5 scale chose and doubled all 36 interior predictions");
            return 0;
        }
        if (filter_v5) {
            std::puts("PASS: stock FSR 3.1.6 optical-flow V5 filter preserved 84 interior vectors and removed the outlier");
            return 0;
        }
        if (flow_v5) {
            std::puts("PASS: stock FSR 3.1.6 optical-flow V5 matched 16 interior motion vectors and 36 scene-change reset vectors");
            return 0;
        }
        if (divergence || interpolation_setup || interpolation_reconstruct || interpolation_previous_depth ||
            interpolation_game_vectors || interpolation_game_pyramid || interpolation_flow_vectors ||
            interpolation_disocclusion || interpolation_main || interpolation_output_pyramid || interpolation_final) {
            return 0;
        }
        if (histogram) {
            std::puts("PASS: source-built FSR 3.1.6 scene-change histogram matched all 2304 R32_UINT bins");
            return 0;
        }
        if (pyramid) {
            std::puts("PASS: source-built FSR 3.1.6 optical-flow pyramid matched all 1365 R8_UINT pixels across six levels");
            return 0;
        }
        std::puts(luma ? "PASS: source-built FSR 3.1.6 optical-flow luma matched all 1024 R8_UINT pixels"
                       : "PASS: source-built FSR 3.1.6 reactive mask matched all 128 R8 pixels");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
