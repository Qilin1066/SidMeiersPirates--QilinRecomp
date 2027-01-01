#pragma once

#include "d3d9_programs.hpp"

#ifdef PIRATES_TEST_GPU
#include "vulkan_smoke.hpp"
#endif

#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

// A 16x16 offscreen target that runs one D3D9 program pair and returns its floating-point pixels.
namespace pirates::test {

using Vertex = std::array<d3d9::Vector4, 16>; // Indexed by attribute location.

#ifdef PIRATES_TEST_GPU

struct TextureData {
    std::vector<d3d9::Vector4> texels; // 4x4, or empty for opaque black.
};

class Gpu {
public:
    Gpu() : instance_(loader_.create_instance({}, nullptr, &validation_)), messenger_(validation_.watch(instance_)) {
        for (auto& candidate : instance_.enumeratePhysicalDevices()) {
            if (const auto adapter = smoke::find_graphics_queue(candidate)) {
                physical_ = candidate;
                family_ = adapter->queue_family;
                name_ = adapter->properties.deviceName.data();
                break;
            }
        }
        if (!*physical_) throw std::runtime_error("No Vulkan 1.3 graphics queue");
        constexpr float priority = 1;
        const vk::DeviceQueueCreateInfo queue{
            .queueFamilyIndex = family_, .queueCount = 1, .pQueuePriorities = &priority};
        vk::PhysicalDeviceVulkan13Features modern{.synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
        const vk::PhysicalDeviceFeatures features{.largePoints = VK_TRUE, .shaderClipDistance = VK_TRUE};
        device_ = physical_.createDevice({.pNext = &modern, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                          .pEnabledFeatures = &features});
        queue_ = device_.getQueue(family_, 0);
        pool_ = device_.createCommandPool({.queueFamilyIndex = family_});
        sampler_ = device_.createSampler({.addressModeU = vk::SamplerAddressMode::eRepeat,
                                          .addressModeV = vk::SamplerAddressMode::eRepeat});
        filtering_ = device_.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
                                            .addressModeU = vk::SamplerAddressMode::eRepeat,
                                            .addressModeV = vk::SamplerAddressMode::eRepeat});
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        constexpr auto stages = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
        for (std::uint32_t index = 0; index < 18; ++index) {
            bindings.push_back({.binding = index, .descriptorType = index < 2 ? vk::DescriptorType::eUniformBuffer
                                                                            : vk::DescriptorType::eCombinedImageSampler,
                                .descriptorCount = 1, .stageFlags = stages});
        }
        set_layout_ = device_.createDescriptorSetLayout({.bindingCount = 18, .pBindings = bindings.data()});
        layout_ = device_.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &*set_layout_});
    }

    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    // Mesa's llvmpipe gives two programs coordinates that differ in the last bit, and one exactly between two texels (a
    // cube face's middle) then takes either: on a processor, a comparison of random ones filters, which has no such edge.
    void filter_on_a_processor(bool on) {
        filtered_ = on && physical_.getProperties().deviceType == vk::PhysicalDeviceType::eCpu;
    }
    [[nodiscard]] bool validated() const noexcept { return validation_.enabled(); }
    void require_clean() const { validation_.require_clean(); }

    std::vector<d3d9::Vector4> draw(const d3d9::ProgramPair& programs, std::span<const Vertex> vertices,
                                    std::span<const TextureData> textures, bool points) {
        constexpr auto format = vk::Format::eR32G32B32A32Sfloat;
        constexpr vk::Extent2D extent{16, 16};
        const auto pipeline = create_pipeline(programs, points, format);
        const auto vertex_buffer = upload(std::as_bytes(vertices), vk::BufferUsageFlagBits::eVertexBuffer);
        const auto target = create_image(extent, vk::ImageUsageFlagBits::eColorAttachment |
                                                     vk::ImageUsageFlagBits::eTransferSrc);
        const auto readback = create_buffer(16 * 16 * 16, vk::BufferUsageFlagBits::eTransferDst);

        const std::array sizes{vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 2},
                               vk::DescriptorPoolSize{vk::DescriptorType::eCombinedImageSampler, 16}};
        const auto descriptor_pool = device_.createDescriptorPool(
            {.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet, .maxSets = 1, .poolSizeCount = 2,
             .pPoolSizes = sizes.data()});
        const auto sets = device_.allocateDescriptorSets({.descriptorPool = *descriptor_pool, .descriptorSetCount = 1,
                                                          .pSetLayouts = &*set_layout_});
        std::vector<Buffer> buffers;
        std::vector<Texture> images;
        const std::array blocks{std::span<const std::byte>(programs.vertex_constants),
                                std::span<const std::byte>(programs.pixel_constants)};
        for (std::uint32_t index = 0; index < 2; ++index) {
            if (blocks[index].empty()) continue;
            buffers.push_back(upload(blocks[index], vk::BufferUsageFlagBits::eUniformBuffer));
            const vk::DescriptorBufferInfo info{.buffer = *buffers.back().buffer, .range = vk::WholeSize};
            device_.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet = *sets[0], .dstBinding = index,
                .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &info}, {});
        }

        auto commands = device_.allocateCommandBuffers({.commandPool = *pool_, .commandBufferCount = 1});
        const auto& command = commands[0];
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (std::uint32_t index = 0; index < 16; ++index) {
            if (!(programs.pixel->sampler_mask & (1u << index))) continue;
            std::vector<d3d9::Vector4> texels(16, {0, 0, 0, 1});
            if (index < textures.size() && !textures[index].texels.empty()) texels = textures[index].texels;
            // The faces of a cube or the slices of a volume repeat the texels.
            const auto kind = programs.pixel->sampler_kinds[index];
            const auto copies = kind == d3d9::ImageKind::cube ? 6u : kind == d3d9::ImageKind::volume ? 4u : 1u;
            for (std::uint32_t copy = 1; copy < copies; ++copy) {
                for (std::size_t texel = 0; texel < 16; ++texel) texels.push_back(texels[texel]);
            }
            const auto layers = kind == d3d9::ImageKind::cube ? 6u : 1u;
            const auto depth = kind == d3d9::ImageKind::volume ? 4u : 1u;
            buffers.push_back(upload(std::as_bytes(std::span(texels)), vk::BufferUsageFlagBits::eTransferSrc));
            images.push_back(
                create_image({4, 4}, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst, kind));
            const auto image = *images.back().image;
            transition(command, image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal);
            command.copyBufferToImage(
                *buffers.back().buffer, image, vk::ImageLayout::eTransferDstOptimal,
                vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, layers},
                                    .imageExtent = {4, 4, depth}});
            transition(command, image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal);
            const vk::DescriptorImageInfo info{filtered_ ? *filtering_ : *sampler_, *images.back().view, vk::ImageLayout::eShaderReadOnlyOptimal};
            device_.updateDescriptorSets(
                vk::WriteDescriptorSet{.dstSet = *sets[0],
                                       .dstBinding = 2 + index,
                                       .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                       .pImageInfo = &info},
                {});
        }
        transition(command, *target.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
        const vk::RenderingAttachmentInfo attachment{.imageView = *target.view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal, .loadOp = vk::AttachmentLoadOp::eClear,
            .storeOp = vk::AttachmentStoreOp::eStore};
        command.beginRendering({.renderArea = {{}, extent}, .layerCount = 1, .colorAttachmentCount = 1,
                                .pColorAttachments = &attachment});
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
        command.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout_, 0, *sets[0], {});
        command.bindVertexBuffers(0, *vertex_buffer.buffer, vk::DeviceSize{0});
        command.draw(static_cast<std::uint32_t>(vertices.size()), 1, 0, 0);
        command.endRendering();
        transition(command, *target.image, vk::ImageLayout::eColorAttachmentOptimal,
                   vk::ImageLayout::eTransferSrcOptimal);
        command.copyImageToBuffer(*target.image, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer,
                                  vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                                      .imageExtent = {16, 16, 1}});
        const vk::MemoryBarrier2 host{.srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device_.createFence({});
        const vk::CommandBufferSubmitInfo submitted{.commandBuffer = *command};
        queue_.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &submitted}, *fence);
        if (device_.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
            device_.waitIdle();
            throw std::runtime_error("The test draw timed out");
        }
        std::vector<d3d9::Vector4> pixels(16 * 16);
        std::memcpy(pixels.data(), readback.memory.mapMemory(0, vk::WholeSize), pixels.size() * 16);
        readback.memory.unmapMemory();
        return pixels;
    }

private:
    struct Buffer {
        vk::raii::DeviceMemory memory;
        vk::raii::Buffer buffer;
    };
    struct Texture {
        vk::raii::DeviceMemory memory;
        vk::raii::Image image;
        vk::raii::ImageView view;
    };

    std::uint32_t memory_type(std::uint32_t allowed, vk::MemoryPropertyFlags flags) const {
        const auto properties = physical_.getMemoryProperties();
        for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
            if ((allowed & (1u << index)) && (properties.memoryTypes[index].propertyFlags & flags) == flags)
                return index;
        }
        throw std::runtime_error("No suitable Vulkan memory type");
    }
    Buffer create_buffer(vk::DeviceSize size, vk::BufferUsageFlags usage) const {
        auto buffer = device_.createBuffer({.size = size, .usage = usage});
        const auto needs = buffer.getMemoryRequirements();
        auto memory = device_.allocateMemory(
            {.allocationSize = needs.size,
             .memoryTypeIndex = memory_type(needs.memoryTypeBits, vk::MemoryPropertyFlagBits::eHostVisible |
                                                                      vk::MemoryPropertyFlagBits::eHostCoherent)});
        buffer.bindMemory(*memory, 0);
        return {std::move(memory), std::move(buffer)};
    }
    Buffer upload(std::span<const std::byte> bytes, vk::BufferUsageFlags usage) const {
        auto result = create_buffer(bytes.size(), usage);
        std::memcpy(result.memory.mapMemory(0, vk::WholeSize), bytes.data(), bytes.size());
        result.memory.unmapMemory();
        return result;
    }
    Texture create_image(vk::Extent2D extent, vk::ImageUsageFlags usage,
                         d3d9::ImageKind kind = d3d9::ImageKind::flat) const {
        const bool cube = kind == d3d9::ImageKind::cube;
        const bool volume = kind == d3d9::ImageKind::volume;
        const auto layers = cube ? 6u : 1u;
        constexpr auto format = vk::Format::eR32G32B32A32Sfloat;
        auto image = device_.createImage(
            {.flags = cube ? vk::ImageCreateFlagBits::eCubeCompatible : vk::ImageCreateFlags{},
             .imageType = volume ? vk::ImageType::e3D : vk::ImageType::e2D, .format = format,
             .extent = {extent.width, extent.height, volume ? 4u : 1u}, .mipLevels = 1, .arrayLayers = layers,
             .usage = usage});
        const auto needs = image.getMemoryRequirements();
        auto memory = device_.allocateMemory({.allocationSize = needs.size, .memoryTypeIndex = memory_type(
            needs.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal)});
        image.bindMemory(*memory, 0);
        const auto type = cube ? vk::ImageViewType::eCube : volume ? vk::ImageViewType::e3D : vk::ImageViewType::e2D;
        auto view = device_.createImageView({.image = *image, .viewType = type, .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, layers}});
        return {std::move(memory), std::move(image), std::move(view)};
    }
    static void transition(const vk::raii::CommandBuffer& command, vk::Image image, vk::ImageLayout from,
                           vk::ImageLayout to) {
        constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
        constexpr auto access = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        const vk::ImageMemoryBarrier2 barrier{.srcStageMask = all, .srcAccessMask = access, .dstStageMask = all,
            .dstAccessMask = access, .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
            .dstQueueFamilyIndex = vk::QueueFamilyIgnored, .image = image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, vk::RemainingArrayLayers}};
        command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    }
    vk::raii::Pipeline create_pipeline(const d3d9::ProgramPair& programs, bool points, vk::Format format) const {
        const auto vertex = smoke::create_shader_module(device_, programs.vertex->spirv);
        const auto pixel = smoke::create_shader_module(device_, programs.pixel->spirv);
        const std::array stages{vk::PipelineShaderStageCreateInfo{
                                    .stage = vk::ShaderStageFlagBits::eVertex, .module = *vertex, .pName = "main"},
                                vk::PipelineShaderStageCreateInfo{
                                    .stage = vk::ShaderStageFlagBits::eFragment, .module = *pixel, .pName = "main"}};
        const vk::VertexInputBindingDescription binding{.stride = sizeof(Vertex)};
        std::vector<vk::VertexInputAttributeDescription> attributes;
        for (std::uint32_t location = 0; location < 16; ++location) {
            if (programs.vertex->attribute_mask & (1u << location))
                attributes.push_back({location, 0, format, location * 16});
        }
        const vk::PipelineVertexInputStateCreateInfo input{.vertexBindingDescriptionCount = 1,
            .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size()),
            .pVertexAttributeDescriptions = attributes.data()};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{
            .topology = points ? vk::PrimitiveTopology::ePointList : vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0, 0, 16, 16, 0, 1};
        const vk::Rect2D scissor{{}, {16, 16}};
        const vk::PipelineViewportStateCreateInfo view{.viewportCount = 1, .pViewports = &viewport, .scissorCount = 1,
                                                       .pScissors = &scissor};
        const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1};
        const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        constexpr auto rgba = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        const vk::PipelineColorBlendAttachmentState blend{.colorWriteMask = rgba};
        const vk::PipelineColorBlendStateCreateInfo blending{.attachmentCount = 1, .pAttachments = &blend};
        const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
        return device_.createGraphicsPipeline(nullptr, {.pNext = &rendering, .stageCount = 2, .pStages = stages.data(),
            .pVertexInputState = &input, .pInputAssemblyState = &assembly, .pViewportState = &view,
            .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blending,
            .layout = *layout_});
    }

    smoke::VulkanValidationLog validation_;
    smoke::VulkanLoader loader_;
    vk::raii::Instance instance_;
    vk::raii::DebugUtilsMessengerEXT messenger_;
    vk::raii::PhysicalDevice physical_{nullptr};
    std::uint32_t family_{};
    std::string name_;
    vk::raii::Device device_{nullptr};
    vk::raii::Queue queue_{nullptr};
    vk::raii::CommandPool pool_{nullptr};
    vk::raii::Sampler sampler_{nullptr};
    vk::raii::Sampler filtering_{nullptr};
    bool filtered_{};
    vk::raii::DescriptorSetLayout set_layout_{nullptr};
    vk::raii::PipelineLayout layout_{nullptr};
};

#endif

} // namespace pirates::test
