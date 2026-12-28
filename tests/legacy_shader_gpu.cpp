#include "vulkan_legacy_shader.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <format>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates::smoke;

constexpr vk::Format target_format = vk::Format::eR8G8B8A8Unorm;
constexpr vk::Extent2D target_size{8, 8};
constexpr vk::DeviceSize target_bytes = target_size.width * target_size.height * 4;
constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr GuestDrawLabel guest{.eip = 0x00401000u, .draw_id = 17u, .state_key = 0xD3900001u};

struct Vertex {
    std::array<float, 4> position;
    std::array<float, 4> color;
};

constexpr std::array<float, 4> vertex_color{0.25f, 0.5f, 0.75f, 1.0f};
constexpr std::array vertices{Vertex{{-1, -1, 0.5f, 1}, vertex_color},
                              Vertex{{3, -1, 0.5f, 1}, vertex_color},
                              Vertex{{-1, 3, 0.5f, 1}, vertex_color}};

std::uint32_t memory_type(const vk::raii::PhysicalDevice& physical, vk::MemoryRequirements requirements,
                          vk::MemoryPropertyFlags flags) {
    const auto properties = physical.getMemoryProperties();
    for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    throw std::runtime_error("No suitable Vulkan memory type for translated draw");
}

struct BoundBuffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

BoundBuffer host_buffer(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                        vk::DeviceSize size, vk::BufferUsageFlags usage) {
    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    auto buffer = device.createBuffer(vk::BufferCreateInfo{.size = size, .usage = usage});
    const auto requirements = buffer.getMemoryRequirements();
    auto memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size, .memoryTypeIndex = memory_type(physical, requirements, host),
    });
    buffer.bindMemory(*memory, 0);
    return {std::move(memory), std::move(buffer)};
}

vk::raii::RenderPass create_pass(const vk::raii::Device& device) {
    const vk::AttachmentDescription attachment{
        .format = target_format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::eTransferSrcOptimal,
    };
    const vk::AttachmentReference reference{.attachment = 0, .layout = vk::ImageLayout::eColorAttachmentOptimal};
    const vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &reference,
    };
    const vk::SubpassDependency readback{
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .dstStageMask = vk::PipelineStageFlagBits::eTransfer,
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    return device.createRenderPass(vk::RenderPassCreateInfo{
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass,
        .dependencyCount = 1, .pDependencies = &readback,
    });
}

vk::raii::Pipeline create_pipeline(const vk::raii::Device& device, const DebugUtils& debug,
                                   vk::RenderPass pass, vk::PipelineLayout layout) {
    // Original synthetic VS 3.0: DCL POSITION0/COLOR0 for each interface, then MOV each input.
    constexpr std::uint32_t dcl = 0x0200001F;
    constexpr std::uint32_t mov = 0x02000001;
    constexpr std::uint32_t position = 0x80000000;
    constexpr std::uint32_t color = 0x8000000A;
    constexpr std::array vertex_code{
        0xFFFE0300u,
        dcl, position, 0x900F0000u,
        dcl, color, 0x900F0001u,
        dcl, position, 0xE00F0000u,
        dcl, color, 0xE00F0001u,
        mov, 0xE00F0000u, 0x90E40000u,
        mov, 0xE00F0001u, 0x90E40001u,
        0x0000FFFFu,
    };
    using namespace pirates::shader;
    FixedFunctionState pixel_state;
    pixel_state.texture_factor = {0.5f, 1.0f, 1.0f, 1.0f};
    TextureStage stage;
    stage.color = {TextureOp::modulate, {TextureArgument{TextureSource::diffuse}, TextureArgument{TextureSource::factor}}};
    stage.alpha = {TextureOp::select1, {TextureArgument{TextureSource::diffuse}}};
    stage.texture_bound = false;
    pixel_state.stages.push_back(stage);
    const auto vertex = create_d3d_shader(device, vertex_code, debug, "Synthetic D3D9 position/color VS");
    const auto pixel = create_fixed_function_shader(device, pixel_state, debug, "Synthetic D3D9 diffuse combiner PS");
    if (vertex.stage != Stage::vertex || pixel.stage != Stage::fragment) {
        throw std::runtime_error("The translated shaders have unexpected stages");
    }

    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = *vertex.module, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = *pixel.module, .pName = "main"},
    };
    const vk::VertexInputBindingDescription binding{.stride = sizeof(Vertex)};
    const std::array attributes{
        vk::VertexInputAttributeDescription{.location = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                            .offset = offsetof(Vertex, position)},
        vk::VertexInputAttributeDescription{.location = 1, .format = vk::Format::eR32G32B32A32Sfloat,
                                            .offset = offsetof(Vertex, color)},
    };
    const vk::PipelineVertexInputStateCreateInfo inputs{
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size()),
        .pVertexAttributeDescriptions = attributes.data(),
    };
    const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
    const vk::Viewport viewport{
        .width = static_cast<float>(target_size.width), .height = static_cast<float>(target_size.height), .maxDepth = 1,
    };
    const vk::Rect2D scissor{.extent = target_size};
    const vk::PipelineViewportStateCreateInfo bounds{
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor,
    };
    const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill, .lineWidth = 1};
    const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineColorBlendAttachmentState blend_attachment{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &blend_attachment};
    return device.createGraphicsPipeline(nullptr, vk::GraphicsPipelineCreateInfo{
        .stageCount = static_cast<std::uint32_t>(stages.size()), .pStages = stages.data(),
        .pVertexInputState = &inputs, .pInputAssemblyState = &assembly, .pViewportState = &bounds,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blend,
        .layout = layout, .renderPass = pass,
    });
}

void verify_draw(const vk::raii::PhysicalDevice& physical, std::uint32_t family, const DebugUtils& debug) {
    const auto device = create_device(physical, family);
    const auto queue = device.getQueue(family, 0);
    vk::raii::DeviceMemory image_memory{nullptr};
    const auto image = device.createImage(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = target_format,
        .extent = {target_size.width, target_size.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
    });
    const auto requirements = image.getMemoryRequirements();
    image_memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(physical, requirements, vk::MemoryPropertyFlagBits::eDeviceLocal),
    });
    image.bindMemory(*image_memory, 0);
    debug.name(device, *image, "D3D9 triangle color target", guest);
    const auto view = device.createImageView(vk::ImageViewCreateInfo{
        .image = *image, .viewType = vk::ImageViewType::e2D, .format = target_format, .subresourceRange = color_range,
    });
    const auto pass = create_pass(device);
    const auto framebuffer = device.createFramebuffer(vk::FramebufferCreateInfo{
        .renderPass = *pass, .attachmentCount = 1, .pAttachments = &*view,
        .width = target_size.width, .height = target_size.height, .layers = 1,
    });
    const auto layout = device.createPipelineLayout({});
    const auto pipeline = create_pipeline(device, debug, *pass, *layout);
    debug.name(device, *pipeline, "D3D9 triangle pipeline", guest);
    const auto vertex = host_buffer(physical, device, sizeof(vertices), vk::BufferUsageFlagBits::eVertexBuffer);
    const auto readback = host_buffer(physical, device, target_bytes, vk::BufferUsageFlagBits::eTransferDst);
    debug.name(device, *vertex.buffer, "D3D9 triangle vertices", guest);
    debug.name(device, *readback.buffer, "D3D9 triangle color readback", guest);
    std::memcpy(vertex.memory.mapMemory(0, sizeof(vertices)), vertices.data(), sizeof(vertices));
    vertex.memory.unmapMemory();

    const auto pool = device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = *pool, .commandBufferCount = 1,
    });
    const auto& command = commands.front();
    debug.name(device, *command, "Translated D3D9 triangle commands", guest);
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    {
        const DebugUtils::ScopedLabel frame(debug, command, "D3D9 offscreen pass", guest);
        const vk::ClearValue clear{.color = vk::ClearColorValue{.float32 = std::array{0.0f, 0.0f, 0.0f, 0.0f}}};
        command.beginRenderPass(vk::RenderPassBeginInfo{
            .renderPass = *pass, .framebuffer = *framebuffer, .renderArea = {.extent = target_size},
            .clearValueCount = 1, .pClearValues = &clear,
        }, vk::SubpassContents::eInline);
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
        constexpr std::array<vk::DeviceSize, 1> offsets{0};
        command.bindVertexBuffers(0, *vertex.buffer, offsets);
        {
            const DebugUtils::ScopedLabel draw(debug, command, "D3D9 DrawPrimitive triangle", guest);
            command.draw(3, 1, 0, 0);
        }
        command.endRenderPass();
    }
    const vk::BufferImageCopy copy{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {target_size.width, target_size.height, 1},
    };
    command.copyImageToBuffer(*image, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer, copy);
    const vk::MemoryBarrier2 transfer_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &transfer_barrier});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Translated draw timed out");
    }

    constexpr auto pixel_offset = (target_size.width * (target_size.height / 2) + target_size.width / 2) * 4;
    std::array<std::uint8_t, 4> pixel{};
    const auto* bytes = static_cast<const std::uint8_t*>(readback.memory.mapMemory(0, target_bytes));
    std::memcpy(pixel.data(), bytes + pixel_offset, pixel.size());
    readback.memory.unmapMemory();
    constexpr std::array<int, 4> expected{32, 128, 191, 255};
    for (std::size_t channel = 0; channel < pixel.size(); ++channel) {
        if (std::abs(static_cast<int>(pixel[channel]) - expected[channel]) > 1) {
            throw std::runtime_error(std::format(
                "Translated draw RGBA was ({}, {}, {}, {}), expected approximately (32, 128, 191, 255)",
                pixel[0], pixel[1], pixel[2], pixel[3]));
        }
    }
}

std::string verify_adapter(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    bool debug_enabled = false;
    const auto instance = loader.create_instance({}, &debug_enabled, &validation);
    const auto messenger = validation.watch(instance);
    const DebugUtils debug(debug_enabled);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (const auto adapter = find_graphics_queue(physical)) {
            verify_draw(physical, adapter->queue_family, debug);
            return adapter->properties.deviceName.data();
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics queue for translated draw");
}

} // namespace

int main() {
    try {
        VulkanValidationLog validation;
        const auto adapter = verify_adapter(validation);
        validation.require_clean();
        std::printf("PASS: translated D3D9 triangle and fixed-function pixel readback on %s\n", adapter.c_str());
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Translated draw failed: %s\n", error.what());
        return 1;
    }
}
