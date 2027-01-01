#include "vulkan_replay_capture.hpp"

#include "vulkan_graphics_pipeline_cache.hpp"
#include "vulkan_histogram.hpp"
#include "vulkan_smoke.hpp"
#include "vulkan_stretch_rect.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace pirates::smoke {
namespace {

constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr vk::ImageSubresourceLayers color_layer{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1,
};
constexpr vk::Format rgba_unorm = vk::Format::eR8G8B8A8Unorm;
constexpr auto transfer_image_usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc;
constexpr vk::Extent2D histogram_extent{280, 128};
constexpr vk::Extent2D scaled_histogram_extent{2 * histogram_extent.width, 2 * histogram_extent.height};

struct Blit {
    vk::Extent2D extent;
    ColorBlitRect source;
    ColorBlitRect destination;
    StretchRectFilter filter;
    std::optional<vk::ClearColorValue> clear;
    bool in_place{};
};

struct Capture {
    vk::Extent2D extent;
    vk::Format format;
    vk::ClearValue clear;
    std::optional<std::uint32_t> replay_state;
    std::span<const std::uint32_t> histogram;
    std::optional<Blit> blit;
};

struct ReplayGraphics {
    vk::raii::RenderPass pass{nullptr};
    vk::raii::PipelineLayout layout{nullptr};
    std::unique_ptr<GraphicsPipelineCache> family;
    GraphicsPipelineCache::Lease previous_pipeline;
};

struct PipelineCacheKey {
    std::uint32_t vendor;
    std::uint32_t device;
    std::array<std::uint8_t, VK_UUID_SIZE> uuid{};

    bool operator==(const PipelineCacheKey&) const = default;
};

class ReplayPipelineCache {
public:
    std::shared_ptr<const std::vector<std::uint8_t>> seed(const PipelineCacheKey& key) {
        const std::lock_guard lock(mutex_);
        return key_ == key ? bytes_ : nullptr;
    }

    std::size_t remember(const PipelineCacheKey& key, std::vector<std::uint8_t> data) {
        constexpr std::size_t maximum_bytes = 4 * 1024 * 1024;
        if (data.empty() || data.size() > maximum_bytes) {
            return 0;
        }
        const auto size = data.size();
        auto shared = std::make_shared<const std::vector<std::uint8_t>>(std::move(data));
        const std::lock_guard lock(mutex_);
        key_ = key;
        bytes_ = std::move(shared);
        return size;
    }

private:
    std::mutex mutex_;
    PipelineCacheKey key_{};
    std::shared_ptr<const std::vector<std::uint8_t>> bytes_;
};

using ReplayColor = std::array<std::uint32_t, 4>;

// Original minimal SPIR-V 1.0, independently checked with PiratesShaderTranslate validate.
// Vertex: gl_Position = vec4[3](vec4(-1,-1,0,1), vec4(3,-1,0,1), vec4(-1,3,0,1))[gl_VertexIndex];
constexpr std::uint32_t vertex_spirv[]{
    0x07230203, 0x00010000, 0, 28, 0,
    0x00020011, 1, // OpCapability Shader
    0x0003000e, 0, 1, // OpMemoryModel Logical GLSL450
    0x0007000f, 0, 23, 0x6e69616d, 0, 20, 21, // OpEntryPoint Vertex %main "main" %position %vertexIndex
    0x00040047, 20, 11, 0, // OpDecorate %position BuiltIn Position
    0x00040047, 21, 11, 42, // OpDecorate %vertexIndex BuiltIn VertexIndex
    0x00020013, 1, // OpTypeVoid
    0x00030021, 2, 1, // OpTypeFunction
    0x00030016, 3, 32, // OpTypeFloat
    0x00040017, 4, 3, 4, // OpTypeVector
    0x00040015, 5, 32, 1, // OpTypeInt
    0x0004002b, 5, 6, 3, // OpConstant length
    0x0004001c, 7, 4, 6, // OpTypeArray
    0x00040020, 8, 6, 7, // OpTypePointer Private array
    0x00040020, 9, 6, 4, // OpTypePointer Private vec4
    0x00040020, 10, 3, 4, // OpTypePointer Output vec4
    0x00040020, 11, 1, 5, // OpTypePointer Input int
    0x0004002b, 3, 12, 0xbf800000, // OpConstant -1.0
    0x0004002b, 3, 13, 0x40400000, // OpConstant 3.0
    0x0004002b, 3, 14, 0, // OpConstant 0.0
    0x0004002b, 3, 15, 0x3f800000, // OpConstant 1.0
    0x0007002c, 4, 16, 12, 12, 14, 15, // OpConstantComposite vertex 0
    0x0007002c, 4, 17, 13, 12, 14, 15, // OpConstantComposite vertex 1
    0x0007002c, 4, 18, 12, 13, 14, 15, // OpConstantComposite vertex 2
    0x0006002c, 7, 19, 16, 17, 18, // OpConstantComposite positions
    0x0004003b, 10, 20, 3, // OpVariable Output
    0x0004003b, 11, 21, 1, // OpVariable Input
    0x0005003b, 8, 22, 6, 19, // OpVariable Private initialized to positions
    0x00050036, 1, 23, 0, 2, // OpFunction
    0x000200f8, 24, // OpLabel
    0x0004003d, 5, 25, 21, // OpLoad vertex index
    0x00050041, 9, 26, 22, 25, // OpAccessChain indexed vertex
    0x0004003d, 4, 27, 26, // OpLoad position
    0x0003003e, 20, 27, // OpStore gl_Position
    0x000100fd, // OpReturn
    0x00010038, // OpFunctionEnd
};

// Fragment: layout(location=0) out uvec4 color; layout(push_constant) uniform P { uvec4 rgba; } p;
// void main() { color = p.rgba; } The integer attachment avoids floating-point color quantization.
constexpr std::uint32_t fragment_spirv[]{
    0x07230203, 0x00010000, 0, 16, 0,
    0x00020011, 1, // OpCapability Shader
    0x0003000e, 0, 1, // OpMemoryModel Logical GLSL450
    0x0006000f, 4, 12, 0x6e69616d, 0, 11, // OpEntryPoint Fragment %main "main" %color
    0x00030010, 12, 7, // OpExecutionMode OriginUpperLeft
    0x00030047, 5, 2, // OpDecorate push constant struct Block
    0x00050048, 5, 0, 35, 0, // OpMemberDecorate push constant color Offset 0
    0x00040047, 11, 30, 0, // OpDecorate %color Location 0
    0x00020013, 1, // OpTypeVoid
    0x00030021, 2, 1, // OpTypeFunction
    0x00040015, 3, 32, 0, // OpTypeInt uint
    0x00040017, 4, 3, 4, // OpTypeVector uvec4
    0x0003001e, 5, 4, // OpTypeStruct
    0x0004002b, 3, 6, 0, // OpConstant 0
    0x00040020, 7, 9, 5, // OpTypePointer PushConstant struct
    0x00040020, 8, 9, 4, // OpTypePointer PushConstant uvec4
    0x00040020, 9, 3, 4, // OpTypePointer Output uvec4
    0x0004003b, 7, 10, 9, // OpVariable PushConstant
    0x0004003b, 9, 11, 3, // OpVariable Output
    0x00050036, 1, 12, 0, 2, // OpFunction
    0x000200f8, 13, // OpLabel
    0x00050041, 8, 14, 10, 6, // OpAccessChain push constant color
    0x0004003d, 4, 15, 14, // OpLoad color
    0x0003003e, 11, 15, // OpStore color target
    0x000100fd, // OpReturn
    0x00010038, // OpFunctionEnd
};

std::uint32_t memory_type(const vk::raii::PhysicalDevice& physical, std::uint32_t allowed,
                          vk::MemoryPropertyFlags flags) {
    const auto properties = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((allowed & (1u << index)) && (properties.memoryTypes[index].propertyFlags & flags) == flags) {
            return index;
        }
    }
    throw std::runtime_error("No Vulkan memory type for replay screenshot");
}

vk::raii::DeviceMemory allocate_memory(const vk::raii::Device& device, const vk::raii::PhysicalDevice& physical,
                                      vk::MemoryRequirements requirements, vk::MemoryPropertyFlags flags) {
    return device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(physical, requirements.memoryTypeBits, flags),
    });
}

vk::raii::RenderPass create_pass(const vk::raii::Device& device, vk::Format format) {
    const vk::AttachmentDescription target{
        .format = format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eUndefined,
        .finalLayout = vk::ImageLayout::eTransferSrcOptimal,
    };
    constexpr vk::AttachmentReference attachment{.attachment = 0, .layout = vk::ImageLayout::eColorAttachmentOptimal};
    const vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    };
    constexpr vk::SubpassDependency readback{
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput,
        .dstStageMask = vk::PipelineStageFlagBits::eTransfer,
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    return device.createRenderPass(vk::RenderPassCreateInfo{
        .attachmentCount = 1, .pAttachments = &target, .subpassCount = 1, .pSubpasses = &subpass,
        .dependencyCount = 1, .pDependencies = &readback,
    });
}

void draw_replay_bands(const vk::raii::CommandBuffer& command, const DebugUtils& debug,
                       const vk::raii::Pipeline& pipeline, const vk::raii::PipelineLayout& layout,
                       vk::Extent2D extent, std::uint32_t state) {
    command.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
    command.setViewport(0, vk::Viewport{.width = static_cast<float>(extent.width),
                                        .height = static_cast<float>(extent.height), .maxDepth = 1});
    const auto red = state & 0xff;
    const auto green = (state >> 8) & 0xff;
    const auto blue = (state >> 16) & 0xff;
    const std::array colors{ReplayColor{red, green, blue, 255}, ReplayColor{state >> 24, blue, green ^ 0xff, 255}};
    for (std::size_t band = 0; band < colors.size(); ++band) {
        const DebugUtils::ScopedLabel draw_label(debug, command, "Replay state color band",
                                                 GuestDrawLabel{.draw_id = band, .state_key = state});
        command.setScissor(0, vk::Rect2D{.offset = {static_cast<std::int32_t>(band * (extent.width / 2)), 0},
                                         .extent = {extent.width / 2, extent.height}});
        command.pushConstants<std::uint32_t>(*layout, vk::ShaderStageFlagBits::eFragment, 0, colors[band]);
        command.draw(3, 1, 0, 0);
    }
}

struct TransferImage {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
};

TransferImage create_transfer_image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                    vk::Extent2D extent, vk::Format format) {
    vk::raii::DeviceMemory memory{nullptr};
    auto image = device.createImage(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = format,
        .extent = {extent.width, extent.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
        .usage = transfer_image_usage,
    });
    memory = allocate_memory(device, physical, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    return {std::move(memory), std::move(image)};
}

void blit_for_readback(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination, const Blit& blit,
                       const StretchRectPlan& plan, const StretchRectTemporaryImages& temporary) {
    using Stage = vk::PipelineStageFlagBits2;
    const auto write_stage = stretch_rect_destination_stage(plan);
    if (!write_stage && !blit.clear) {
        throw std::invalid_argument("An empty Vulkan capture blit requires a clear color");
    }
    vk::ImageMemoryBarrier2 barrier{
        .dstStageMask = blit.clear ? Stage::eClear : write_stage,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = destination,
        .subresourceRange = color_range,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    if (blit.clear) {
        command.clearColorImage(destination, vk::ImageLayout::eTransferDstOptimal, *blit.clear, color_range);
        if (write_stage) {
            barrier.srcStageMask = Stage::eClear;
            barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            barrier.dstStageMask = write_stage;
            barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
            command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        }
    }
    static_cast<void>(record_stretch_rect(command, plan, source, destination, temporary));
    barrier.srcStageMask = write_stage;
    if (blit.clear) {
        barrier.srcStageMask |= Stage::eClear;
    }
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = Stage::eCopy;
    barrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
    barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
    barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

ReplayFrame render(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family,
                   const DebugUtils& debug, const Capture& capture, ReplayGraphics& replay,
                   ReplayPipelineCacheStats* cache_stats = nullptr) {
    const auto extent = capture.extent;
    const auto format = capture.format;
    const auto output_extent = capture.blit ? capture.blit->extent : extent;
    const bool in_place = capture.blit && capture.blit->in_place;
    if (in_place && (format != rgba_unorm || output_extent != extent)) {
        throw std::invalid_argument("In-place replay blit requires an equal-sized RGBA capture target");
    }
    const auto pixel_bytes = vk::DeviceSize{output_extent.width} * output_extent.height * 4;
    const auto queue = device.getQueue(family, 0);
    const GuestDrawLabel guest{.state_key = capture.replay_state};
    const std::string label = capture.replay_state ? "Replay screenshot" : "Histogram screenshot";
    auto image_usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc;
    if (in_place) {
        image_usage |= vk::ImageUsageFlagBits::eTransferDst;
    }
    vk::raii::DeviceMemory image_memory{nullptr};
    const auto image = device.createImage(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = format,
        .extent = {extent.width, extent.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
        .usage = image_usage,
    });
    image_memory = allocate_memory(device, physical, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*image_memory, 0);
    debug.name(device, *image, label + " color target", guest);
    const auto view = device.createImageView(vk::ImageViewCreateInfo{
        .image = *image, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = color_range,
    });
    vk::raii::RenderPass histogram_pass{nullptr};
    if (!capture.replay_state) {
        histogram_pass = create_pass(device, format);
    } else if (!*replay.pass) {
        replay.pass = create_pass(device, format);
    }
    const auto pass = capture.replay_state ? *replay.pass : *histogram_pass;
    const auto framebuffer = device.createFramebuffer(vk::FramebufferCreateInfo{
        .renderPass = pass, .attachmentCount = 1, .pAttachments = &*view,
        .width = extent.width, .height = extent.height, .layers = 1,
    });
    if (capture.replay_state && !replay.family) {
        constexpr vk::PushConstantRange push_color{
            .stageFlags = vk::ShaderStageFlagBits::eFragment, .size = sizeof(ReplayColor),
        };
        replay.layout = device.createPipelineLayout(vk::PipelineLayoutCreateInfo{
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push_color,
        });
        static ReplayPipelineCache reusable;
        const auto properties = physical.getProperties();
        PipelineCacheKey key{properties.vendorID, properties.deviceID};
        std::ranges::copy(properties.pipelineCacheUUID, key.uuid.begin());
        const auto bytes = reusable.seed(key);
        const auto seed = bytes ? std::span<const std::uint8_t>(*bytes) : std::span<const std::uint8_t>{};
        replay.family = std::make_unique<GraphicsPipelineCache>(
            device, create_shader_module(device, vertex_spirv, debug, "Replay full-screen triangle VS"),
            create_shader_module(device, fragment_spirv, debug, "Replay integer color PS"),
            GraphicsPipelineFamily{.layout = *replay.layout, .render_pass = pass, .bindings = {}, .attributes = {}},
            1, seed);
        replay.previous_pipeline = replay.family->acquire({});
        // Replay uses one pipeline. Changed guest colors are push constants and do not change it.
        const auto stored = bytes ? 0 : reusable.remember(key, replay.family->driver_data());
        if (cache_stats) {
            *cache_stats = {bytes ? bytes->size() : 0, stored, 1};
        }
        debug.name(device, **replay.previous_pipeline, "Replay screenshot graphics pipeline");
    } else if (capture.replay_state) {
        const auto pipeline = replay.family->acquire({});
        if (cache_stats && pipeline != replay.previous_pipeline) {
            ++cache_stats->pipelines_created;
        }
        replay.previous_pipeline = pipeline;
    }

    std::optional<TransferImage> blit_target;
    std::optional<TransferImage> scratch_target;
    std::optional<TransferImage> padded_source;
    std::optional<TransferImage> snapshot;
    StretchRectPlan blit_plan{};
    if (capture.blit) {
        const auto limits = physical.getImageFormatProperties(
            rgba_unorm, vk::ImageType::e2D, vk::ImageTiling::eOptimal, transfer_image_usage, {}).maxExtent;
        std::optional<vk::Extent2D> padding_limit;
        constexpr auto padding_features = vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eTransferDst;
        const auto source_features = physical.getFormatProperties(format).optimalTilingFeatures;
        const auto destination_features =
            in_place ? source_features : physical.getFormatProperties(rgba_unorm).optimalTilingFeatures;
        if ((source_features & padding_features) == padding_features) {
            const auto bounds = physical.getImageFormatProperties(
                format, vk::ImageType::e2D, vk::ImageTiling::eOptimal, transfer_image_usage, {}).maxExtent;
            padding_limit = vk::Extent2D{bounds.width, bounds.height};
        }
        blit_plan = plan_stretch_rect(
            {format, extent, image_usage, source_features},
            {rgba_unorm, output_extent, in_place ? image_usage : transfer_image_usage, destination_features},
            {.source = capture.blit->source, .destination = capture.blit->destination,
             .filter = capture.blit->filter, .same_image = in_place},
            {.output_scratch = {limits.width, limits.height}, .padded_source = padding_limit});
        if (!in_place) {
            blit_target.emplace(create_transfer_image(physical, device, output_extent, rgba_unorm));
            debug.name(device, *blit_target->image, label + " RGBA blit target", guest);
        } else if (stretch_rect_destination_stage(blit_plan)) {
            snapshot.emplace(create_transfer_image(physical, device, extent, format));
            debug.name(device, *snapshot->image, label + " in-place blit snapshot", guest);
        }
        if (const auto* scratch = std::get_if<ColorBlitScratchPlan>(&blit_plan.color)) {
            scratch_target.emplace(create_transfer_image(physical, device, scratch->extent, rgba_unorm));
            debug.name(device, *scratch_target->image, label + " RGBA scratch blit target", guest);
            if (scratch->source_padding) {
                padded_source.emplace(create_transfer_image(physical, device, scratch->source_padding->extent, format));
                debug.name(device, *padded_source->image, label + " padded blit source", guest);
            }
        }
    }

    vk::raii::DeviceMemory readback_memory{nullptr};
    const auto readback = device.createBuffer(vk::BufferCreateInfo{
        .size = pixel_bytes, .usage = vk::BufferUsageFlagBits::eTransferDst,
    });
    readback_memory = allocate_memory(device, physical, readback.getMemoryRequirements(),
                                      vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
    readback.bindMemory(*readback_memory, 0);
    debug.name(device, *readback, label + " readback buffer", guest);
    const auto pool = device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = *pool, .commandBufferCount = 1,
    });
    const auto& command = commands.front();
    debug.name(device, *command, label + " command buffer", guest);
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    {
        const DebugUtils::ScopedLabel pass_label(debug, command, label + " render pass", guest);
        command.beginRenderPass(vk::RenderPassBeginInfo{
            .renderPass = pass, .framebuffer = *framebuffer, .renderArea = {.extent = extent},
            .clearValueCount = 1, .pClearValues = &capture.clear,
        }, vk::SubpassContents::eInline);
        if (capture.replay_state) {
            draw_replay_bands(command, debug, *replay.previous_pipeline, replay.layout, extent, *capture.replay_state);
        } else {
            const DebugUtils::ScopedLabel overlay(debug, command, "Frame-time histogram");
            draw_frame_histogram(command, extent, capture.histogram);
        }
        command.endRenderPass();
    }
    if (capture.blit) {
        const StretchRectTemporaryImages temporary{
            .scratch = scratch_target ? *scratch_target->image : vk::Image{},
            .padded_source = padded_source ? *padded_source->image : vk::Image{},
            .snapshot = snapshot ? *snapshot->image : vk::Image{},
        };
        if (in_place) {
            const DebugUtils::ScopedLabel blit_label(debug, command, "Blit in place from snapshot");
            static_cast<void>(record_stretch_rect(command, blit_plan, *image, *image, temporary));
        } else {
            const DebugUtils::ScopedLabel blit_label(debug, command, "Scale BGRA to RGBA");
            blit_for_readback(command, *image, *blit_target->image, *capture.blit, blit_plan, temporary);
        }
    }
    {
        const DebugUtils::ScopedLabel readback_label(debug, command, label + " readback", guest);
        const vk::BufferImageCopy copy{
            .imageSubresource = color_layer,
            .imageExtent = {output_extent.width, output_extent.height, 1},
        };
        const auto output = blit_target ? *blit_target->image : *image;
        command.copyImageToBuffer(output, vk::ImageLayout::eTransferSrcOptimal, *readback, copy);
        constexpr vk::MemoryBarrier2 to_host{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
    }
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Timed out during " + label + " readback");
    }

    ReplayFrame frame{output_extent.width, output_extent.height, std::vector<std::uint8_t>(pixel_bytes)};
    std::memcpy(frame.rgba.data(), readback_memory.mapMemory(0, pixel_bytes), frame.rgba.size());
    readback_memory.unmapMemory();
    return frame;
}

auto with_capture_device(const Capture& settings, VulkanValidationLog& validation, const auto& work) {
    const VulkanLoader loader;
    bool debug_enabled = false;
    const auto instance = loader.create_instance({}, &debug_enabled, &validation);
    const auto messenger = validation.watch(instance);
    const DebugUtils debug(debug_enabled);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (physical.getProperties().apiVersion < VK_API_VERSION_1_3) {
            continue;
        }
        const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
        using Feature = vk::FormatFeatureFlagBits;
        auto required = Feature::eColorAttachment | Feature::eTransferSrc;
        if (settings.blit) {
            required |= Feature::eBlitSrc;
            if (settings.blit->filter == StretchRectFilter::linear) {
                required |= Feature::eSampledImageFilterLinear;
            }
            constexpr auto output = Feature::eBlitDst | Feature::eTransferDst | Feature::eTransferSrc;
            if ((physical.getFormatProperties(rgba_unorm).optimalTilingFeatures & output) != output) {
                continue;
            }
        }
        if (!features.get<vk::PhysicalDeviceVulkan13Features>().synchronization2 ||
            (physical.getFormatProperties(settings.format).optimalTilingFeatures & required) != required) {
            continue;
        }
        const auto families = physical.getQueueFamilyProperties();
        for (std::uint32_t family = 0; family < families.size(); ++family) {
            if (families[family].queueCount && (families[family].queueFlags & vk::QueueFlagBits::eGraphics)) {
                const auto device = create_device(physical, family);
                return work(physical, device, family, debug);
            }
        }
    }
    throw std::runtime_error(settings.blit
        ? "No Vulkan 1.3 graphics queue supports BGRA-to-RGBA blit readback"
        : "No Vulkan 1.3 graphics queue supports offscreen readback");
}

ReplayFrame capture(const Capture& settings, VulkanValidationLog& validation) {
    return with_capture_device(settings, validation, [&](const auto& physical, const auto& device, auto family,
                                                         const DebugUtils& debug) {
        ReplayGraphics replay;
        return render(physical, device, family, debug, settings, replay);
    });
}

ReplayFrame capture_histogram_blit(std::span<const std::uint32_t> bins, const Blit& blit) {
    VulkanValidationLog validation;
    constexpr vk::ClearValue clear{.color = vk::ClearColorValue{.float32 = std::array{0.25f, 0.5f, 0.75f, 0.5f}}};
    auto frame = capture({histogram_extent, vk::Format::eB8G8R8A8Unorm, clear, std::nullopt, bins, blit}, validation);
    validation.require_clean();
    return frame;
}

} // namespace

ReplayFrame capture_replay_frame(std::uint32_t frame_state, ReplayPipelineCacheStats* cache_stats) {
    auto frames = capture_replay_frames(std::span{&frame_state, 1}, cache_stats);
    return std::move(frames.front());
}

std::vector<ReplayFrame> capture_replay_frames(std::span<const std::uint32_t> frame_states,
                                             ReplayPipelineCacheStats* cache_stats) {
    if (cache_stats) {
        *cache_stats = {};
    }
    if (frame_states.empty()) {
        return {};
    }
    VulkanValidationLog validation;
    constexpr vk::ClearValue clear{.color = vk::ClearColorValue{.uint32 = std::array{0u, 0u, 0u, 0u}}};
    Capture settings{{64, 64}, vk::Format::eR8G8B8A8Uint, clear, std::nullopt, {}, std::nullopt};
    auto frames = with_capture_device(settings, validation, [&](const auto& physical, const auto& device, auto family,
                                                                const DebugUtils& debug) {
        ReplayGraphics replay;
        std::vector<ReplayFrame> output;
        output.reserve(frame_states.size());
        for (const auto state : frame_states) {
            settings.replay_state = state;
            output.push_back(render(physical, device, family, debug, settings, replay, cache_stats));
        }
        return output;
    });
    validation.require_clean();
    return frames;
}

ReplayFrame capture_frame_histogram(std::span<const std::uint32_t> bins) {
    VulkanValidationLog validation;
    constexpr vk::ClearValue clear{.color = vk::ClearColorValue{.float32 = std::array{0.25f, 0.5f, 0.75f, 1.0f}}};
    auto frame = capture({histogram_extent, rgba_unorm, clear, std::nullopt, bins, std::nullopt}, validation);
    validation.require_clean();
    return frame;
}

ReplayFrame capture_scaled_histogram(std::span<const std::uint32_t> bins) {
    return capture_histogram_blit(bins, {
        .extent = scaled_histogram_extent,
        .source = {{0, 0}, {280, 128}},
        .destination = {{0, 0}, {560, 256}},
        .filter = StretchRectFilter::point,
        .clear = std::nullopt,
    });
}

ReplayFrame capture_linear_histogram(std::span<const std::uint32_t> bins) {
    return capture_histogram_blit(bins, {
        .extent = scaled_histogram_extent,
        .source = {{4, 4}, {276, 124}},
        .destination = {{12, 6}, {556, 246}},
        .filter = StretchRectFilter::linear,
        .clear = vk::ClearColorValue{.float32 = std::array{0.75f, 0.25f, 0.5f, 0.25f}},
    });
}

ReplayFrame capture_clipped_histogram(std::span<const std::uint32_t> bins) {
    return capture_histogram_blit(bins, {
        .extent = scaled_histogram_extent,
        .source = {{-6, -4}, {266, 132}},
        .destination = {{-10, 8}, {534, 280}},
        .filter = StretchRectFilter::linear,
        .clear = vk::ClearColorValue{.float32 = std::array{0.75f, 0.25f, 0.5f, 0.25f}},
    });
}

ReplayFrame capture_flipped_histogram(std::span<const std::uint32_t> bins) {
    return capture_histogram_blit(bins, {
        .extent = scaled_histogram_extent,
        .source = {{266, -4}, {-6, 132}},
        .destination = {{-10, 284}, {534, 12}},
        .filter = StretchRectFilter::linear,
        .clear = vk::ClearColorValue{.float32 = std::array{0.75f, 0.25f, 0.5f, 0.25f}},
    });
}

ReplayFrame capture_fractional_histogram(std::span<const std::uint32_t> bins) {
    return capture_histogram_blit(bins, {
        .extent = scaled_histogram_extent,
        .source = {{4, 4}, {276, 124}},
        .destination = {{-7, 6}, {537, 246}},
        .filter = StretchRectFilter::linear,
        .clear = vk::ClearColorValue{.float32 = std::array{0.75f, 0.25f, 0.5f, 0.25f}},
    });
}

ReplayFrame capture_padded_histogram(std::span<const std::uint32_t> bins) {
    return capture_histogram_blit(bins, {
        .extent = scaled_histogram_extent,
        .source = {{-1, -1}, {281, 129}},
        .destination = {{8, 6}, {431, 201}},
        .filter = StretchRectFilter::linear,
        .clear = vk::ClearColorValue{.float32 = std::array{0.75f, 0.25f, 0.5f, 0.25f}},
    });
}

ReplayFrame capture_in_place_histogram(std::span<const std::uint32_t> bins, bool fully_clipped) {
    VulkanValidationLog validation;
    constexpr vk::ClearValue clear{.color = vk::ClearColorValue{.float32 = std::array{0.25f, 0.5f, 0.75f, 0.5f}}};
    const Blit blit{
        .extent = histogram_extent,
        .source = {{4, 4}, {140, 60}},
        .destination = fully_clipped ? ColorBlitRect{{280, 128}, {552, 240}} : ColorBlitRect{{70, 16}, {342, 128}},
        .filter = StretchRectFilter::linear,
        .clear = std::nullopt,
        .in_place = true,
    };
    auto frame = capture({histogram_extent, rgba_unorm, clear, std::nullopt, bins, blit}, validation);
    validation.require_clean();
    return frame;
}

std::uint64_t hash_replay_frame(const ReplayFrame& frame) noexcept {
    auto hash = std::uint64_t{14695981039346656037ull};
    for (const auto byte : frame.rgba) {
        hash = (hash ^ byte) * 1099511628211ull;
    }
    return hash;
}

void write_replay_ppm(const std::filesystem::path& path, const ReplayFrame& frame) {
    if (!frame.width || !frame.height || frame.rgba.size() % 4 != 0 ||
        std::uint64_t{frame.width} * frame.height != frame.rgba.size() / 4) {
        throw std::invalid_argument("Invalid replay screenshot dimensions");
    }
    std::ofstream file(path, std::ios::binary);
    file << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
    for (std::size_t offset = 0; offset < frame.rgba.size(); offset += 4) {
        file.write(reinterpret_cast<const char*>(frame.rgba.data() + offset), 3);
    }
    file.close();
    if (!file) {
        throw std::runtime_error("Could not write the replay screenshot");
    }
}

} // namespace pirates::smoke
