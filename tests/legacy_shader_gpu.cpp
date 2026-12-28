#include "vulkan_geometry_staging.hpp"
#include "vulkan_graphics_pipeline_cache.hpp"
#include "vulkan_legacy_shader.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <limits>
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

GraphicsPipelineCache create_cache(const vk::raii::Device& device, vk::RenderPass pass, vk::PipelineLayout layout,
                                   LegacyShaderModule vertex, LegacyShaderModule pixel) {
    if (vertex.stage != pirates::shader::Stage::vertex || pixel.stage != pirates::shader::Stage::fragment) {
        throw std::runtime_error("The translated shaders have unexpected stages");
    }
    const std::array bindings{vk::VertexInputBindingDescription{.stride = sizeof(Vertex)}};
    const std::array attributes{
        vk::VertexInputAttributeDescription{.location = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                            .offset = offsetof(Vertex, position)},
        vk::VertexInputAttributeDescription{.location = 1, .format = vk::Format::eR32G32B32A32Sfloat,
                                            .offset = offsetof(Vertex, color)},
    };
    return GraphicsPipelineCache(device, std::move(vertex.module), std::move(pixel.module), GraphicsPipelineFamily{
        .layout = layout, .render_pass = pass, .bindings = bindings, .attributes = attributes,
    }, 2);
}

GraphicsPipelineCache create_combiner_cache(const vk::raii::Device& device, const DebugUtils& debug,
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
    return create_cache(device, pass, layout,
        create_d3d_shader(device, vertex_code, debug, "Synthetic D3D9 position/color VS"),
        create_fixed_function_shader(device, pixel_state, debug, "Synthetic D3D9 diffuse combiner PS"));
}

GraphicsPipelineCache::Lease check_cache(GraphicsPipelineCache& cache) {
    constexpr vk::StencilOpState stencil{
        .failOp = vk::StencilOp::eKeep, .passOp = vk::StencilOp::eIncrementAndClamp,
        .depthFailOp = vk::StencilOp::eKeep, .compareOp = vk::CompareOp::eEqual,
        .compareMask = 0xff, .writeMask = 0xff,
    };
    constexpr GraphicsPipelineState draw_state{
        .depth_test = true, .depth_write = true, .depth_compare = vk::CompareOp::eLess,
        .stencil_test = true, .front = stencil, .back = stencil,
    };
    const auto require = [](bool condition, const char* message) {
        if (!condition) {
            throw std::runtime_error(message);
        }
    };

    const auto pipeline = cache.acquire(draw_state);
    auto equivalent = draw_state;
    equivalent.blend.srcColorBlendFactor = vk::BlendFactor::eSrcAlpha;
    equivalent.blend.alphaBlendOp = vk::BlendOp::eReverseSubtract;
    equivalent.front.reference = 9;
    equivalent.back.reference = 10;
    equivalent.depth_bias_slope = 7;
    require(cache.acquire(equivalent) == pipeline, "Disabled blend/bias or dynamic stencil reference split a pipeline");

    auto inactive = draw_state;
    inactive.depth_test = false;
    inactive.stencil_test = false;
    const auto disabled = cache.acquire(inactive);
    require(**disabled != **pipeline, "Independent active depth/stencil state shared a pipeline");
    inactive.depth_write = false;
    inactive.depth_compare = vk::CompareOp::eNever;
    inactive.front.passOp = vk::StencilOp::eReplace;
    inactive.back.writeMask = 0x34;
    require(cache.acquire(inactive) == disabled, "Disabled depth/stencil parameters split a pipeline");
    require(cache.acquire(draw_state) == pipeline, "Recently used draw pipeline was lost");

    auto enabled_blend = draw_state;
    enabled_blend.blend.blendEnable = VK_TRUE;
    enabled_blend.blend.colorBlendOp = vk::BlendOp::eMin;
    const auto blend_pipeline = cache.acquire(enabled_blend);
    require(**blend_pipeline != **pipeline, "Active blend state shared a pipeline");
    enabled_blend.blend.srcColorBlendFactor = vk::BlendFactor::eSrcAlpha;
    enabled_blend.blend.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
    require(cache.acquire(enabled_blend) == blend_pipeline, "Ignored min-blend factors split a pipeline");
    require(cache.acquire(draw_state) == pipeline, "LRU evicted the recently used draw pipeline");
    require(**cache.acquire(inactive) != **disabled, "Evicted pipeline was returned instead of recreated");
    require(**cache.acquire(enabled_blend) != **blend_pipeline, "LRU did not evict the least recently used pipeline");

    const auto require_variant = [&](const GraphicsPipelineState& state, const char* message) {
        const auto base = cache.acquire(draw_state);
        require(**cache.acquire(state) != **base, message);
    };
    auto variant = draw_state;
    variant.depth_compare = vk::CompareOp::eGreater;
    require_variant(variant, "Active depth comparison split was lost");
    variant = draw_state;
    variant.back.writeMask = 0;
    require_variant(variant, "Active back stencil mask split was lost");
    variant = draw_state;
    variant.cull = vk::CullModeFlagBits::eBack;
    require_variant(variant, "Cull mode split was lost");
    variant = draw_state;
    variant.front_face = vk::FrontFace::eClockwise;
    require_variant(variant, "Front winding split was lost");
    variant = draw_state;
    variant.depth_bias = true;
    variant.depth_bias_constant = 1;
    const auto bias = cache.acquire(variant);
    const auto unbiased = cache.acquire(draw_state);
    require(**bias != **unbiased, "Enabled depth bias shared a pipeline with disabled bias");
    variant.depth_bias_constant = 2;
    require(**cache.acquire(variant) != **bias, "Active depth bias parameters split was lost");
    require(**unbiased != **pipeline, "Original draw pipeline was never evicted");
    variant.depth_bias_constant = std::numeric_limits<float>::quiet_NaN();
    bool rejected = false;
    try {
        static_cast<void>(cache.acquire(variant));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && cache.acquire(draw_state) == unbiased, "Invalid depth bias disrupted the pipeline cache");
    return pipeline;
}

struct Attachment {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    vk::raii::ImageView view;
};

Attachment create_attachment(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                             vk::Format format, vk::ImageUsageFlags usage, vk::ImageSubresourceRange range,
                             vk::Extent2D extent = target_size) {
    vk::raii::DeviceMemory memory{nullptr};
    auto image = device.createImage(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = format,
        .extent = {extent.width, extent.height, 1}, .mipLevels = range.levelCount, .arrayLayers = 1,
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

using Texel = std::array<std::uint8_t, 4>;
constexpr Texel projected_texel{41, 73, 149, 255};
constexpr Texel other_base_texel{211, 57, 19, 255};
constexpr Texel biased_texel{23, 195, 62, 255};
constexpr vk::ImageSubresourceRange texture_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 2, .layerCount = 1,
};

void upload_texture(const vk::raii::CommandBuffer& command, vk::Image image, const BoundBuffer& upload) {
    std::array<Texel, 20> texels;
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        texels[pixel] = pixel % 4 < 2 ? projected_texel : other_base_texel;
    }
    for (std::size_t pixel = 16; pixel < texels.size(); ++pixel) {
        texels[pixel] = biased_texel;
    }
    std::memcpy(upload.memory.mapMemory(0, sizeof(texels)), texels.data(), sizeof(texels));
    upload.memory.unmapMemory();

    vk::ImageMemoryBarrier2 barrier{
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = texture_range,
    };
    const vk::DependencyInfo dependency{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
    command.pipelineBarrier2(dependency);
    const std::array regions{
        vk::BufferImageCopy{.imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
                            .imageExtent = {4, 4, 1}},
        vk::BufferImageCopy{.bufferOffset = sizeof(Texel) * 16,
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 1, .layerCount = 1},
            .imageExtent = {2, 2, 1}},
    };
    command.copyBufferToImage(*upload.buffer, image, vk::ImageLayout::eTransferDstOptimal, regions);
    barrier.srcStageMask = barrier.dstStageMask;
    barrier.srcAccessMask = barrier.dstAccessMask;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader;
    barrier.dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead;
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    command.pipelineBarrier2(dependency);
}

GraphicsPipelineCache texture_cache(const vk::raii::Device& device, const DebugUtils& debug,
                                    vk::RenderPass pass, vk::PipelineLayout layout, bool sm3, bool biased) {
    constexpr std::uint32_t dcl = 0x0200001Fu;
    constexpr std::uint32_t mov = 0x02000001u;
    constexpr std::array vs2{
        0xFFFE0200u, dcl, 0x80000000u, 0x900F0000u, dcl, 0x80000005u, 0x900F0001u,
        mov, 0xC00F0000u, 0x90E40000u, mov, 0xE00F0000u, 0x90E40001u, 0x0000FFFFu,
    };
    constexpr std::array vs3{
        0xFFFE0300u, dcl, 0x80000000u, 0x900F0000u, dcl, 0x80000005u, 0x900F0001u,
        dcl, 0x80000000u, 0xE00F0000u, dcl, 0x80000005u, 0xE00F0001u,
        mov, 0xE00F0000u, 0x90E40000u, mov, 0xE00F0001u, 0x90E40001u, 0x0000FFFFu,
    };
    const std::array pixel{
        sm3 ? 0xFFFF0300u : 0xFFFF0200u, dcl, sm3 ? 0x80000005u : 0x80000000u,
        sm3 ? 0x900F0000u : 0xB00F0000u, dcl, 0x90000000u, 0xA00F0800u,
        biased ? 0x03020042u : 0x03010042u, 0x800F0000u, sm3 ? 0x90E40000u : 0xB0E40000u, 0xA0E40800u,
        mov, 0x800F0800u, 0x80E40000u, 0x0000FFFFu,
    };
    const auto vertex = sm3 ? std::span<const std::uint32_t>(vs3) : std::span<const std::uint32_t>(vs2);
    return create_cache(device, pass, layout, create_d3d_shader(device, vertex, debug, "Texture test vertex shader"),
                        create_d3d_shader(device, pixel, debug, biased ? "TEXLDB test shader" : "TEXLDP test shader"));
}

void verify_texture_controls(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                             const DebugUtils& debug, DynamicGeometryStaging& staging, vk::RenderPass pass,
                             vk::Framebuffer framebuffer, vk::Image color, const BoundBuffer& readback) {
    const auto texture = create_attachment(physical, device, target_format,
        vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst, texture_range, {4, 4});
    const auto upload = host_buffer(physical, device, sizeof(Texel) * 20, vk::BufferUsageFlagBits::eTransferSrc);
    const auto sampler = device.createSampler(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eNearest, .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest, .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge, .maxLod = 1.0f,
    });
    constexpr auto combined = vk::DescriptorType::eCombinedImageSampler;
    const vk::DescriptorSetLayoutBinding binding{
        .descriptorType = combined, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment,
    };
    const auto set_layout = device.createDescriptorSetLayout({.bindingCount = 1, .pBindings = &binding});
    const auto set_layouts = std::array{*set_layout};
    const auto layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = set_layouts.data()});
    const vk::DescriptorPoolSize pool_size{.type = combined, .descriptorCount = 1};
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                                     .pSetLayouts = set_layouts.data()});
    const auto descriptor = *sets.front();
    const vk::DescriptorImageInfo image_info{
        .sampler = *sampler, .imageView = *texture.view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    device.updateDescriptorSets(vk::WriteDescriptorSet{
        .dstSet = descriptor, .descriptorCount = 1, .descriptorType = combined, .pImageInfo = &image_info,
    }, {});

    const auto slot = staging.begin_frame();
    if (!slot) throw std::runtime_error("Texture test frame slot was busy");
    const auto& command = staging.command();
    upload_texture(command, *texture.image, upload);
    const auto projected_vertices = make_triangle(0.5f, {0.75f, 0.25f, 1.0f, 2.0f});
    auto biased_vertices = make_triangle(0.5f, {0.0f, 0.0f, 0.0f, 1.0f});
    // With a four-pixel viewport, both UV gradients are one base-mip texel per pixel.
    biased_vertices[4].color[0] = 2.0f;
    biased_vertices[5].color[1] = 2.0f;
    const auto index_bytes = std::as_bytes(std::span(indices));
    const std::array geometry{staging.upload(std::as_bytes(std::span(projected_vertices)), index_bytes),
                              staging.upload(std::as_bytes(std::span(biased_vertices)), index_bytes)};
    const std::array clears{
        vk::ClearValue{.color = vk::ClearColorValue{.float32 = std::array{0.0f, 0.0f, 0.0f, 0.0f}}},
        vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = 1.0f}},
    };
    command.beginRenderPass({.renderPass = pass, .framebuffer = framebuffer, .renderArea = {.extent = target_size},
                             .clearValueCount = static_cast<std::uint32_t>(clears.size()), .pClearValues = clears.data()},
                            vk::SubpassContents::eInline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout, 0, descriptor, {});
    std::array<GraphicsPipelineCache::Lease, 4> pipelines;
    constexpr auto half = target_size.width / 2;
    for (unsigned index = 0; index < pipelines.size(); ++index) {
        const auto row = index / 2;
        const auto column = index % 2;
        auto cache = texture_cache(device, debug, pass, *layout, row != 0, column != 0);
        auto& pipeline = pipelines[index];
        pipeline = cache.acquire({});
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, **pipeline);
        command.setViewport(0, vk::Viewport{.x = static_cast<float>(column * half), .y = static_cast<float>(row * half),
            .width = static_cast<float>(half), .height = static_cast<float>(half), .maxDepth = 1.0f});
        command.setScissor(0, vk::Rect2D{.offset = {static_cast<int>(column * half), static_cast<int>(row * half)},
                                        .extent = {half, half}});
        const auto& mesh = geometry[column];
        command.bindVertexBuffers(0, mesh.buffer, mesh.vertex_offset);
        command.bindIndexBuffer(mesh.buffer, mesh.index_offset, vk::IndexType::eUint16);
        command.drawIndexed(3, 1, 0, 0, 0);
    }
    command.endRenderPass();
    command.copyImageToBuffer(color, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer,
        vk::BufferImageCopy{.imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
                            .imageExtent = {target_size.width, target_size.height, 1}});
    const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    staging.submit();
    if (!staging.wait_for_frame(*slot, 5'000'000'000)) throw std::runtime_error("Texture controls draw timed out");

    std::array<Texel, target_pixels> pixels;
    std::memcpy(pixels.data(), readback.memory.mapMemory(0, sizeof(pixels)), sizeof(pixels));
    readback.memory.unmapMemory();
    for (std::uint32_t y = 0; y < target_size.height; ++y) {
        for (std::uint32_t x = 0; x < target_size.width; ++x) {
            const bool biased = x >= half;
            if (pixels[y * target_size.width + x] != (biased ? biased_texel : projected_texel)) {
                throw std::runtime_error(std::format("PS {} {} produced the wrong texel at ({}, {})",
                    y < half ? 2 : 3, biased ? "TEXLDB" : "TEXLDP", x, y));
            }
        }
    }
    std::puts("PASS: 16 RGBA pixels each for PS 2 and PS 3 TEXLDP and TEXLDB");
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
    auto pipeline_cache = create_combiner_cache(device, debug, *pass, *layout);
    const auto pipeline = check_cache(pipeline_cache);
    debug.name(device, **pipeline, "D3D9 triangle pipeline", guest);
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
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, **pipeline);
        constexpr vk::Viewport viewport{
            .width = static_cast<float>(target_size.width), .height = static_cast<float>(target_size.height),
            .maxDepth = 1,
        };
        command.setViewport(0, viewport);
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
        command.setViewport(0, vk::Viewport{
            .y = static_cast<float>(half_height), .width = static_cast<float>(half_width),
            .height = static_cast<float>(half_height), .maxDepth = 1,
        });
        draw(near_geometry, {.offset = {0, half_height}, .extent = {half_width, half_height}}, 1,
             "Accept nearer triangle");
        command.setViewport(0, viewport);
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
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback);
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
        std::printf("PASS: translated D3D9 pipeline reuse, variants, LRU eviction and retained draws on %s\n",
                    adapter.c_str());
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Translated draw failed: %s\n", error.what());
        return 1;
    }
}
