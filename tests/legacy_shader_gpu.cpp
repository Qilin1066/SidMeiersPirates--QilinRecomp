#include "vulkan_geometry_staging.hpp"
#include "vulkan_legacy_shader.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <span>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates::smoke;

constexpr vk::Format target_format = vk::Format::eR8G8B8A8Unorm;
constexpr vk::Extent2D target_size{8, 8};
constexpr std::uint32_t target_pixels = target_size.width * target_size.height;
constexpr vk::DeviceSize depth_offset = target_pixels * 4;
constexpr vk::DeviceSize stencil_offset = depth_offset + target_pixels * 4;
constexpr vk::DeviceSize readback_size = stencil_offset + target_pixels;
constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr vk::ImageSubresourceRange depth_stencil_range{
    .aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil, .levelCount = 1, .layerCount = 1,
};
constexpr GuestDrawLabel guest{.eip = 0x00401000u, .draw_id = 17u, .state_key = 0xD3900001u};

struct Vertex {
    std::array<float, 4> position;
    std::array<float, 4> color;
};

constexpr auto make_triangle(float depth, std::array<float, 4> color) {
    const Vertex degenerate{{0, 0, depth, 1}, {}};
    return std::array{degenerate, degenerate, degenerate, Vertex{{-1, -1, depth, 1}, color},
                      Vertex{{3, -1, depth, 1}, color}, Vertex{{-1, 3, depth, 1}, color}};
}

constexpr auto seed_vertices = make_triangle(0.5f, {0.25f, 0.5f, 0.75f, 1.0f});
constexpr auto far_vertices = make_triangle(0.75f, {0.0f, 1.0f, 0.0f, 1.0f});
constexpr auto near_vertices = make_triangle(0.25f, {1.0f, 0.25f, 0.5f, 1.0f});
constexpr std::array<std::uint16_t, 3> indices{5, 3, 4};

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

vk::raii::RenderPass create_pass(const vk::raii::Device& device, vk::Format depth_stencil_format) {
    const std::array attachments{
        vk::AttachmentDescription{
            .format = target_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare, .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = vk::ImageLayout::eUndefined, .finalLayout = vk::ImageLayout::eTransferSrcOptimal,
        },
        vk::AttachmentDescription{
            .format = depth_stencil_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eClear, .stencilStoreOp = vk::AttachmentStoreOp::eStore,
            .initialLayout = vk::ImageLayout::eUndefined, .finalLayout = vk::ImageLayout::eTransferSrcOptimal,
        },
    };
    const vk::AttachmentReference color{.attachment = 0, .layout = vk::ImageLayout::eColorAttachmentOptimal};
    const vk::AttachmentReference depth_stencil{
        .attachment = 1, .layout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
    };
    const vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
        .pDepthStencilAttachment = &depth_stencil,
    };
    const vk::SubpassDependency readback{
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput |
                        vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests,
        .dstStageMask = vk::PipelineStageFlagBits::eTransfer,
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eDepthStencilAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    return device.createRenderPass(vk::RenderPassCreateInfo{
        .attachmentCount = static_cast<std::uint32_t>(attachments.size()), .pAttachments = attachments.data(),
        .subpassCount = 1, .pSubpasses = &subpass,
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
    const vk::PipelineViewportStateCreateInfo bounds{.viewportCount = 1, .pViewports = &viewport, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill, .lineWidth = 1};
    const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::StencilOpState stencil{
        .failOp = vk::StencilOp::eKeep, .passOp = vk::StencilOp::eIncrementAndClamp,
        .depthFailOp = vk::StencilOp::eKeep, .compareOp = vk::CompareOp::eEqual,
        .compareMask = 0xff, .writeMask = 0xff,
    };
    const vk::PipelineDepthStencilStateCreateInfo depth_stencil{
        .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = vk::CompareOp::eLess,
        .stencilTestEnable = VK_TRUE, .front = stencil, .back = stencil,
    };
    const vk::PipelineColorBlendAttachmentState blend_attachment{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &blend_attachment};
    constexpr std::array dynamic_states{vk::DynamicState::eScissor, vk::DynamicState::eStencilReference};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size()), .pDynamicStates = dynamic_states.data(),
    };
    return device.createGraphicsPipeline(nullptr, vk::GraphicsPipelineCreateInfo{
        .stageCount = static_cast<std::uint32_t>(stages.size()), .pStages = stages.data(),
        .pVertexInputState = &inputs, .pInputAssemblyState = &assembly, .pViewportState = &bounds,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pDepthStencilState = &depth_stencil,
        .pColorBlendState = &blend, .pDynamicState = &dynamic,
        .layout = layout, .renderPass = pass,
    });
}

struct Attachment {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    vk::raii::ImageView view;
};

Attachment create_attachment(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                             vk::Format format, vk::ImageUsageFlags usage, vk::ImageSubresourceRange range) {
    vk::raii::DeviceMemory memory{nullptr};
    auto image = device.createImage(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = format,
        .extent = {target_size.width, target_size.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
        .usage = usage | vk::ImageUsageFlagBits::eTransferSrc,
    });
    const auto requirements = image.getMemoryRequirements();
    memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(physical, requirements, vk::MemoryPropertyFlagBits::eDeviceLocal),
    });
    image.bindMemory(*memory, 0);
    auto view = device.createImageView(vk::ImageViewCreateInfo{
        .image = *image, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = range,
    });
    return {std::move(memory), std::move(image), std::move(view)};
}

void check_pixels(const BoundBuffer& readback, vk::Format depth_stencil_format) {
    std::array<std::uint8_t, readback_size> pixels{};
    std::memcpy(pixels.data(), readback.memory.mapMemory(0, readback_size), pixels.size());
    readback.memory.unmapMemory();

    constexpr std::array<int, 4> seed_color{32, 128, 191, 255};
    constexpr std::array<int, 4> near_color{128, 64, 128, 255};
    constexpr std::array<int, 4> clear_color{};
    for (std::uint32_t y = 0; y < target_size.height; ++y) {
        for (std::uint32_t x = 0; x < target_size.width; ++x) {
            const auto index = y * target_size.width + x;
            const bool left = x < target_size.width / 2;
            const bool bottom = y >= target_size.height / 2;
            const auto& expected_color = left ? (bottom ? near_color : seed_color) : clear_color;
            for (std::size_t channel = 0; channel < expected_color.size(); ++channel) {
                const auto color = pixels[index * 4 + channel];
                if (std::abs(static_cast<int>(color) - expected_color[channel]) > 1) {
                    throw std::runtime_error(std::format("Color at ({}, {}) channel {} was {}, expected {}",
                                                         x, y, channel, color, expected_color[channel]));
                }
            }
            std::uint32_t raw_depth{};
            std::memcpy(&raw_depth, pixels.data() + depth_offset + index * 4, sizeof(raw_depth));
            // Aspect copies use D32_SFLOAT or X8_D24_UNORM_PACK32 for depth, and S8_UINT for stencil.
            const float depth = depth_stencil_format == vk::Format::eD32SfloatS8Uint
                ? std::bit_cast<float>(raw_depth) : static_cast<float>(raw_depth & 0x00ffffffu) / 16777215.0f;
            const float expected_depth = left ? (bottom ? 0.25f : 0.5f) : 1.0f;
            const int expected_stencil = left ? (bottom ? 2 : 1) : 0;
            const auto stencil = pixels[stencil_offset + index];
            if (!(std::abs(depth - expected_depth) <= 0.000001f) || stencil != expected_stencil) {
                throw std::runtime_error(std::format(
                    "Depth/stencil at ({}, {}) was {}/{}, expected {}/{}", x, y, depth, stencil,
                    expected_depth, expected_stencil));
            }
        }
    }
}

void verify_draw(const vk::raii::PhysicalDevice& physical, std::uint32_t family, const DebugUtils& debug,
                 vk::Format depth_stencil_format) {
    const auto device = create_device(physical, family);
    const auto queue = device.getQueue(family, 0);
    const auto color = create_attachment(physical, device, target_format, vk::ImageUsageFlagBits::eColorAttachment,
                                         color_range);
    const auto depth_stencil = create_attachment(physical, device, depth_stencil_format,
                                                 vk::ImageUsageFlagBits::eDepthStencilAttachment, depth_stencil_range);
    debug.name(device, *color.image, "D3D9 triangle color target", guest);
    debug.name(device, *depth_stencil.image, "D3D9 triangle depth and stencil target", guest);
    const auto pass = create_pass(device, depth_stencil_format);
    const std::array views{*color.view, *depth_stencil.view};
    const auto framebuffer = device.createFramebuffer(vk::FramebufferCreateInfo{
        .renderPass = *pass, .attachmentCount = static_cast<std::uint32_t>(views.size()), .pAttachments = views.data(),
        .width = target_size.width, .height = target_size.height, .layers = 1,
    });
    const auto layout = device.createPipelineLayout({});
    const auto pipeline = create_pipeline(device, debug, *pass, *layout);
    debug.name(device, *pipeline, "D3D9 triangle pipeline", guest);
    const auto readback = host_buffer(physical, device, readback_size, vk::BufferUsageFlagBits::eTransferDst);
    debug.name(device, *readback.buffer, "D3D9 triangle color, depth and stencil readback", guest);

    constexpr auto triangle_bytes = sizeof(seed_vertices) + 8; // Three uint16 indices round up to four-byte alignment.
    DynamicGeometryStaging staging(physical, device, queue, family, 2, triangle_bytes * 3);
    const auto frame_slot = staging.begin_frame();
    if (!frame_slot) {
        throw std::runtime_error("Initial geometry frame slot was busy");
    }
    const auto& command = staging.command();
    debug.name(device, *command, "Translated D3D9 triangle commands", guest);
    const auto index_bytes = std::as_bytes(std::span(indices));
    const auto seed = staging.upload(std::as_bytes(std::span(seed_vertices)), index_bytes);
    const auto far_geometry = staging.upload(std::as_bytes(std::span(far_vertices)), index_bytes);
    const auto near_geometry = staging.upload(std::as_bytes(std::span(near_vertices)), index_bytes);
    debug.name(device, seed.buffer, "D3D9 triangle vertices and indices", guest);
    {
        const DebugUtils::ScopedLabel frame(debug, command, "D3D9 offscreen pass", guest);
        const std::array clears{
            vk::ClearValue{.color = vk::ClearColorValue{.float32 = std::array{0.0f, 0.0f, 0.0f, 0.0f}}},
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = 1.0f, .stencil = 0}},
        };
        command.beginRenderPass(vk::RenderPassBeginInfo{
            .renderPass = *pass, .framebuffer = *framebuffer, .renderArea = {.extent = target_size},
            .clearValueCount = static_cast<std::uint32_t>(clears.size()), .pClearValues = clears.data(),
        }, vk::SubpassContents::eInline);
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
        const auto draw = [&](UploadedGeometry geometry, vk::Rect2D scissor, std::uint32_t reference, const char* label) {
            const DebugUtils::ScopedLabel draw_label(debug, command, label, guest);
            command.setScissor(0, scissor);
            command.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, reference);
            const std::array offsets{geometry.vertex_offset};
            command.bindVertexBuffers(0, geometry.buffer, offsets);
            command.bindIndexBuffer(geometry.buffer, geometry.index_offset, vk::IndexType::eUint16);
            command.drawIndexed(3, 1, 0, 0, 0);
        };
        constexpr auto half_width = target_size.width / 2;
        constexpr auto half_height = target_size.height / 2;
        draw(seed, {.extent = {half_width, target_size.height}}, 0, "Write depth and stencil");
        draw(far_geometry, {.extent = {half_width, half_height}}, 1, "Reject farther triangle by depth");
        draw(near_geometry, {.offset = {0, half_height}, .extent = {half_width, half_height}}, 1,
             "Accept nearer triangle");
        draw(near_geometry, {.offset = {half_width, 0}, .extent = {half_width, target_size.height}}, 1,
             "Reject by stencil");
        command.endRenderPass();
    }
    const auto region = [](vk::ImageAspectFlagBits aspect, vk::DeviceSize offset) {
        return vk::BufferImageCopy{
            .bufferOffset = offset, .imageSubresource = {.aspectMask = aspect, .layerCount = 1},
            .imageExtent = {target_size.width, target_size.height, 1},
        };
    };
    command.copyImageToBuffer(*color.image, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer,
                              region(vk::ImageAspectFlagBits::eColor, 0));
    const std::array aspects{region(vk::ImageAspectFlagBits::eDepth, depth_offset),
                             region(vk::ImageAspectFlagBits::eStencil, stencil_offset)};
    command.copyImageToBuffer(*depth_stencil.image, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer, aspects);
    const vk::MemoryBarrier2 transfer_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &transfer_barrier});
    staging.submit();
    if (!staging.wait_for_frame(*frame_slot, 5'000'000'000)) {
        throw std::runtime_error("Translated draw timed out");
    }

    check_pixels(readback, depth_stencil_format);
}

std::string verify_adapter(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    bool debug_enabled = false;
    const auto instance = loader.create_instance({}, &debug_enabled, &validation);
    const auto messenger = validation.watch(instance);
    const DebugUtils debug(debug_enabled);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (const auto adapter = find_graphics_queue(physical)) {
            constexpr std::array formats{vk::Format::eD32SfloatS8Uint, vk::Format::eD24UnormS8Uint};
            constexpr auto required =
                vk::FormatFeatureFlagBits::eDepthStencilAttachment | vk::FormatFeatureFlagBits::eTransferSrc;
            bool verified = false;
            for (const auto format : formats) {
                if ((physical.getFormatProperties(format).optimalTilingFeatures & required) == required) {
                    verify_draw(physical, adapter->queue_family, debug, format);
                    verified = true;
                    std::printf("PASS: all 64 color, depth and stencil pixels matched for %s\n",
                                vk::to_string(format).c_str());
                }
            }
            if (!verified) {
                continue;
            }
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
        std::printf("PASS: translated D3D9 indexed draws with depth and stencil tests on %s\n", adapter.c_str());
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Translated draw failed: %s\n", error.what());
        return 1;
    }
}
