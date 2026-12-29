#include "vulkan_smoke.hpp"
#include "vulkan_surface_store.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {

using namespace pirates::smoke;
using Usage = vk::ImageUsageFlagBits;
using Feature = vk::FormatFeatureFlagBits;
using Stage = vk::PipelineStageFlagBits2;
using Access = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;

constexpr auto format = vk::Format::eB8G8R8A8Unorm;
constexpr auto transfer = Usage::eTransferSrc | Usage::eTransferDst;
constexpr auto color_target = transfer | Usage::eColorAttachment;
constexpr auto needed = Feature::eTransferSrc | Feature::eTransferDst | Feature::eBlitSrc | Feature::eBlitDst |
                        Feature::eColorAttachment;
constexpr vk::Extent2D small{2, 2};
constexpr vk::Extent2D large{4, 4};
constexpr std::array<std::uint32_t, 4> input{0xff002153u, 0xff346578u, 0xff459abcu, 0xff701139u};

struct Readback {
    std::array<std::uint32_t, 16> direct;
    std::array<std::uint32_t, 16> clipped;
    std::array<std::uint32_t, 4> reflected;
};

void require(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

template <typename Error = std::invalid_argument, typename Action>
void reject(Action action, const char* description) {
    try {
        action();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(description);
}

struct Buffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

Buffer host_buffer(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, vk::DeviceSize size,
                   vk::BufferUsageFlagBits usage) {
    vk::raii::DeviceMemory memory{nullptr};
    auto buffer = device.createBuffer({.size = size, .usage = usage});
    const auto requirements = buffer.getMemoryRequirements();
    const auto properties = physical.getMemoryProperties();
    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type) {
        if ((requirements.memoryTypeBits & (1u << type)) &&
            (properties.memoryTypes[type].propertyFlags & host) == host) {
            memory = device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = type});
            buffer.bindMemory(*memory, 0);
            return {std::move(memory), std::move(buffer)};
        }
    }
    throw std::runtime_error("No host-coherent memory for the surface store test");
}

void barrier(const vk::raii::CommandBuffer& command, const VulkanSurface& surface, Layout before, Layout after,
             vk::PipelineStageFlags2 source, vk::AccessFlags2 source_access,
             vk::PipelineStageFlags2 destination, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 image{
        .srcStageMask = source, .srcAccessMask = source_access, .dstStageMask = destination,
        .dstAccessMask = destination_access, .oldLayout = before, .newLayout = after,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = surface.image(), .subresourceRange = surface.range(),
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image});
}

vk::BufferImageCopy region(vk::Extent2D extent, vk::DeviceSize offset = 0) {
    return {
        .bufferOffset = offset, .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {extent.width, extent.height, 1},
    };
}

void verify_pixels(const Readback& output) {
    for (std::size_t y = 0; y < large.height; ++y) {
        for (std::size_t x = 0; x < large.width; ++x) {
            const auto index = y * large.width + x;
            require(output.direct[index] == input[(y / 2) * 2 + x / 2],
                    "Persistent scaled surface changed a quadrant color");
            const auto expected = x < 3 && y < 3 ? input[(y > 0 ? 2u : 0u) + (x > 0 ? 1u : 0u)] : 0u;
            require(output.clipped[index] == expected, "Persistent scratch blit changed clipping or sampling");
        }
    }
    require(output.reflected == std::array{input[1], input[0], input[3], input[2]},
            "Persistent same-image blit did not use its source snapshot");
}

void check_gpu(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family) {
    VulkanSurfaceStore store(physical, device);
    reject([&] { static_cast<void>(store.create({format, {}, transfer})); }, "Accepted a zero-sized surface");
    const auto max_image = physical.getProperties().limits.maxImageDimension2D;
    reject([&] { static_cast<void>(store.create({format, {max_image + 1, 1}, transfer})); },
           "Accepted a surface beyond the physical device limit");
    reject([&] { static_cast<void>(store.create({vk::Format::eR8G8B8A8Uint, small, transfer})); },
           "Accepted an unsupported color format");
    reject([&] { static_cast<void>(store.create({format, small, Usage::eDepthStencilAttachment})); },
           "Accepted a color surface as depth/stencil");

    const auto src_id = store.create({format, small, color_target});
    const auto dst_id = store.create({format, large, color_target});
    const auto clipped_id = store.create({format, large, transfer});
    auto source = store.acquire(src_id);
    auto destination = store.acquire(dst_id);
    auto clipped = store.acquire(clipped_id);
    require(source->view() && destination->view() && !clipped->view() &&
                source->description().extent == small && source->description().usage == color_target,
            "Persistent surface lost image metadata or view usage");
    VulkanSurfaceStore other_store(physical, device);
    const auto unrelated = other_store.create({format, small, transfer});
    reject([&] { static_cast<void>(store.acquire(unrelated)); }, "Resolved a surface from a different store");
    const auto disposable = store.create({format, small, transfer});
    const std::weak_ptr<const VulkanSurface> weak = store.acquire(disposable);
    require(!weak.expired() && store.release(disposable) && weak.expired(),
            "Surface store kept an unleased allocation after retirement");

    auto scale = store.prepare_stretch_rect(src_id, dst_id, {.filter = StretchRectFilter::point});
    auto crop = store.prepare_stretch_rect(src_id, clipped_id, {
        .destination = ColorBlitRect{{-1, -1}, {3, 3}}, .filter = StretchRectFilter::point,
    });
    auto mirror = store.prepare_stretch_rect(src_id, src_id, {.destination = ColorBlitRect{{2, 0}, {0, 2}}});
    auto empty = store.prepare_stretch_rect(src_id, dst_id, {.destination = ColorBlitRect{{4, 0}, {8, 4}}});
    const vk::raii::CommandBuffer no_commands{nullptr};
    require(!empty.destination_stage() && !empty.record(no_commands), "An empty surface blit recorded work");
    reject([&] { static_cast<void>(scale.record(no_commands)); }, "Accepted a null command for a nonempty blit");
    require(scale.source_stages() == Stage::eBlit && scale.destination_stage() == Stage::eBlit &&
                crop.source_stages() == Stage::eBlit && crop.destination_stage() == Stage::eCopy &&
                mirror.source_stages() == Stage::eCopy && mirror.destination_stage() == Stage::eBlit,
            "Surface blit exposes wrong barrier stages");

    const auto upload = host_buffer(physical, device, sizeof(input), vk::BufferUsageFlagBits::eTransferSrc);
    const auto readback = host_buffer(physical, device, sizeof(Readback), vk::BufferUsageFlagBits::eTransferDst);
    std::memcpy(upload.memory.mapMemory(0, sizeof(input)), input.data(), sizeof(input));
    upload.memory.unmapMemory();

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    barrier(command, *source, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {}, Stage::eCopy, Access::eTransferWrite);
    command.copyBufferToImage(*upload.buffer, source->image(), Layout::eTransferDstOptimal, region(small));
    barrier(command, *source, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal, Stage::eCopy,
            Access::eTransferWrite, scale.source_stages(), Access::eTransferRead);
    barrier(command, *destination, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
            scale.destination_stage(), Access::eTransferWrite);
    barrier(command, *clipped, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {}, Stage::eClear, Access::eTransferWrite);
    command.clearColorImage(clipped->image(), Layout::eTransferDstOptimal, vk::ClearColorValue{.float32 = {}},
                            clipped->range());
    barrier(command, *clipped, Layout::eTransferDstOptimal, Layout::eTransferDstOptimal, Stage::eClear,
            Access::eTransferWrite, crop.destination_stage(), Access::eTransferWrite);
    require(scale.record(command) && crop.record(command), "A nonempty surface blit did not record work");
    reject<std::logic_error>([&] { static_cast<void>(scale.record(command)); }, "Recorded a blit twice");
    barrier(command, *destination, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
            scale.destination_stage(), Access::eTransferWrite, Stage::eCopy, Access::eTransferRead);
    barrier(command, *clipped, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
            crop.destination_stage(), Access::eTransferWrite, Stage::eCopy, Access::eTransferRead);
    barrier(command, *source, Layout::eTransferSrcOptimal, Layout::eTransferSrcOptimal, scale.source_stages(),
            Access::eTransferRead, mirror.source_stages(), Access::eTransferRead);
    require(mirror.record(command), "Same-image surface blit did not record work");
    command.copyImageToBuffer(destination->image(), Layout::eTransferSrcOptimal, *readback.buffer,
                              region(large, offsetof(Readback, direct)));
    command.copyImageToBuffer(clipped->image(), Layout::eTransferSrcOptimal, *readback.buffer,
                              region(large, offsetof(Readback, clipped)));
    command.copyImageToBuffer(source->image(), Layout::eTransferSrcOptimal, *readback.buffer,
                              region(small, offsetof(Readback, reflected)));
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();

    require(store.release(src_id) && store.release(dst_id) && store.release(clipped_id) && !store.release(src_id),
            "Retiring a surface did not invalidate its ID");
    reject([&] { static_cast<void>(store.acquire(src_id)); }, "Resolved a retired surface ID");
    require(store.create({format, small, transfer}) != src_id, "Reused a retired surface ID");
    source.reset();
    destination.reset();
    clipped.reset();
    // Only the prepared work retains the original images and its temporaries
    // by the time Vulkan starts to execute this command buffer.
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo submission{.commandBuffer = *command};
    const vk::SubmitInfo2 batch{.commandBufferInfoCount = 1, .pCommandBufferInfos = &submission};
    device.getQueue(family, 0).submit2(batch, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Persistent surface readback timed out");
    }
    Readback output{};
    std::memcpy(&output, readback.memory.mapMemory(0, sizeof(output)), sizeof(output));
    readback.memory.unmapMemory();
    verify_pixels(output);
}

void run(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto graph = find_graphics_queue(physical);
        const auto features = physical.getFormatProperties(format).optimalTilingFeatures;
        if (graph && (features & needed) == needed) {
            const auto device = create_device(physical, graph->queue_family);
            check_gpu(physical, device, graph->queue_family);
            return;
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics adapter supports the required BGRA8 blits");
}

} // namespace

int main() {
    try {
        VulkanValidationLog validation;
        run(validation);
        validation.require_clean();
        std::puts("PASS: persistent Vulkan surfaces preserve scaled, clipped and reflected pixels after release");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
