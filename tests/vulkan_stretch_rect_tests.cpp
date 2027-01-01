#include "vulkan_smoke.hpp"
#include "vulkan_stretch_rect.hpp"

#ifdef PIRATES_TEST_D3D9_GUEST
#include "win32_d3d9.hpp"
#endif

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates::smoke;
using Usage = vk::ImageUsageFlagBits;
using Feature = vk::FormatFeatureFlagBits;
using Aspect = vk::ImageAspectFlagBits;
using Stage = vk::PipelineStageFlagBits2;
using Access = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;

constexpr vk::Extent2D size{4, 4};
constexpr std::size_t texels = size.width * size.height;
constexpr auto depth_usage = Usage::eDepthStencilAttachment | Usage::eTransferSrc | Usage::eTransferDst;
constexpr auto depth_features = Feature::eDepthStencilAttachment | Feature::eTransferSrc | Feature::eTransferDst;
constexpr vk::ImageSubresourceRange depth_range{
    .aspectMask = Aspect::eDepth | Aspect::eStencil, .levelCount = 1, .layerCount = 1,
};

struct Planes {
    std::array<std::uint32_t, texels> depth;
    std::array<std::uint8_t, texels> stencil;
};

constexpr std::array transfer_regions{
    vk::BufferImageCopy{.imageSubresource = {.aspectMask = Aspect::eDepth, .layerCount = 1},
                        .imageExtent = {size.width, size.height, 1}},
    vk::BufferImageCopy{.bufferOffset = offsetof(Planes, stencil),
                        .imageSubresource = {.aspectMask = Aspect::eStencil, .layerCount = 1},
                        .imageExtent = {size.width, size.height, 1}},
};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check_planning() {
    constexpr StretchRectSurface depth{
        .format = vk::Format::eD24UnormS8Uint, .extent = size, .usage = depth_usage, .features = depth_features,
        .plain_depth_stencil = true,
    };
    constexpr auto color_features =
        Feature::eTransferSrc | Feature::eTransferDst | Feature::eBlitSrc | Feature::eBlitDst;
    constexpr StretchRectSurface color{
        .format = vk::Format::eR8G8B8A8Unorm, .extent = size, .usage = Usage::eTransferSrc | Usage::eTransferDst,
        .features = color_features,
    };
    const auto reject = [](const StretchRectSurface& from, const StretchRectSurface& to,
                           const StretchRectRequest& request = {}) {
        try {
            static_cast<void>(plan_stretch_rect(from, to, request));
        } catch (const std::invalid_argument&) {
            return;
        }
        throw std::runtime_error("Incompatible StretchRect was accepted");
    };
    const auto copy = plan_stretch_rect(depth, depth);
    require(copy.depth_stencil_format == depth.format && stretch_rect_destination_stage(copy) == Stage::eCopy,
            "Plain depth/stencil did not choose a whole-surface copy");
    reject(depth, depth, {.inside_scene = true});
    reject(depth, depth, {.same_image = true});
    reject(depth, depth, {.filter = StretchRectFilter::point});
    reject(depth, depth, {.destination = ColorBlitRect{{0, 0}, {3, 4}}});
    reject(depth, color);
    auto variant = depth;
    variant.format = vk::Format::eD32SfloatS8Uint;
    reject(depth, variant);
    variant = depth;
    variant.extent = vk::Extent2D{8, 4};
    reject(depth, variant);
    variant = depth;
    variant.discardable = true;
    reject(depth, variant);
    variant = depth;
    variant.plain_depth_stencil = false;
    reject(variant, depth);
    variant = depth;
    variant.samples = vk::SampleCountFlagBits::e2;
    reject(variant, depth);

    auto bgra = color;
    bgra.format = vk::Format::eB8G8R8A8Unorm;
    const auto point = plan_stretch_rect(bgra, color, {.filter = StretchRectFilter::point});
    require(!point.depth_stencil_format && point.filter == vk::Filter::eNearest &&
                stretch_rect_destination_stage(point) == Stage::eBlit,
            "BGRA-to-RGBA point filtering did not choose a blit");
    reject(bgra, color, {.filter = StretchRectFilter::linear});
    bgra.features |= Feature::eSampledImageFilterLinear;
    require(plan_stretch_rect(bgra, color, {.filter = StretchRectFilter::linear}).filter == vk::Filter::eLinear,
            "Supported linear filter was lost");
    reject(bgra, color, {.same_image = true});
    variant = color;
    variant.usage = Usage::eTransferSrc;
    reject(color, variant);
    variant = color;
    variant.format = vk::Format::eR8G8B8A8Uint;
    reject(color, variant);

    const auto empty = plan_stretch_rect(color, color, {.destination = ColorBlitRect{{4, 0}, {8, 4}}});
    const vk::raii::CommandBuffer no_command{nullptr};
    require(!stretch_rect_destination_stage(empty) && !record_stretch_rect(no_command, empty, {}, {}),
            "Empty StretchRect recorded Vulkan work");
}

vk::raii::DeviceMemory allocate(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& properties,
                                vk::MemoryRequirements requirements, vk::MemoryPropertyFlags flags) {
    for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type) {
        if ((requirements.memoryTypeBits & (1u << type)) && (properties.memoryTypes[type].propertyFlags & flags) == flags) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = type});
        }
    }
    throw std::runtime_error("No suitable Vulkan memory type for StretchRect test");
}

struct BoundImage {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
};

BoundImage make_image(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& memory_types,
                       vk::Format format, vk::ImageUsageFlags usage = depth_usage) {
    auto image = device.createImage({
        .imageType = vk::ImageType::e2D, .format = format, .extent = {size.width, size.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal, .usage = usage,
    });
    auto memory = allocate(device, memory_types, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    return {std::move(memory), std::move(image)};
}

struct BoundBuffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

BoundBuffer make_buffer(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& memory_types,
                         vk::BufferUsageFlagBits usage) {
    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    auto buffer = device.createBuffer({.size = sizeof(Planes), .usage = usage});
    auto memory = allocate(device, memory_types, buffer.getMemoryRequirements(), host);
    buffer.bindMemory(*memory, 0);
    return {std::move(memory), std::move(buffer)};
}

void image_barrier(const vk::raii::CommandBuffer& command, vk::Image image, Layout before, Layout after,
                   vk::PipelineStageFlags2 source_stage, vk::AccessFlags2 source_access,
                   vk::PipelineStageFlags2 destination_stage, vk::AccessFlags2 destination_access,
                   vk::ImageSubresourceRange range = depth_range) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source_stage, .srcAccessMask = source_access,
        .dstStageMask = destination_stage, .dstAccessMask = destination_access,
        .oldLayout = before, .newLayout = after, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = range,
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

#ifdef PIRATES_TEST_D3D9_GUEST
// The device and test images outlive the guest. This backend records on the fixture's command buffer.
class GuestStretchBackend final : public pirates::Win32D3d9Backend {
public:
    GuestStretchBackend(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination,
                      StretchRectSurface layout)
        : command_(command), images_{source, destination}, layout_(layout) {}

    std::unique_ptr<pirates::Win32D3d9Surface> create_surface(const pirates::Win32D3d9SurfaceDesc& description) override {
        const bool depth = layout_.plain_depth_stencil;
        const std::uint32_t format = depth ? 75u : 21u; // D24S8 or A8R8G8B8.
        require(description.depth_stencil == depth && !description.discardable && description.format == format &&
                description.width == layout_.extent.width && description.height == layout_.extent.height,
                "D3D9 surface metadata did not reach the backend");
        require(created < images_.size(), "Unexpected guest surface allocation");
        return std::make_unique<Image>(images_[created++]);
    }

    std::uint32_t stretch_rect(pirates::Win32D3d9Surface& source, pirates::Win32D3d9Surface& destination,
                               const pirates::Win32D3d9StretchRect& request) override {
        const auto from = static_cast<const Image&>(source).handle;
        const auto to = static_cast<const Image&>(destination).handle;
        const pirates::Win32D3d9Rect expected_rect{0, 0, static_cast<std::int32_t>(size.width),
                                                  static_cast<std::int32_t>(size.height)};
        const bool depth = layout_.plain_depth_stencil;
        const auto filter = depth ? pirates::Win32D3d9Filter::none : pirates::Win32D3d9Filter::point;
        const std::optional<pirates::Win32D3d9Rect> inset = depth ? std::nullopt :
            std::optional{pirates::Win32D3d9Rect{1, 1, 3, 3}};
        require(from == images_[0] && to == images_[1] && request.source_rect == expected_rect &&
                request.destination_rect == inset && request.filter == filter,
                "Guest StretchRect did not preserve surface identities, rectangle, or filter");
        const auto rectangle = [](const pirates::Win32D3d9Rect& r) {
            return ColorBlitRect{{r.left, r.top}, {r.right, r.bottom}};
        };
        StretchRectRequest validated{.source = rectangle(*request.source_rect),
                                     .filter = depth ? StretchRectFilter::none : StretchRectFilter::point};
        if (request.destination_rect) { validated.destination = rectangle(*request.destination_rect); }
        const auto plan = plan_stretch_rect(layout_, layout_, validated);
        require(record_stretch_rect(command_, plan, from, to), "Guest StretchRect recorded no Vulkan work");
        ++recorded;
        return 0;
    }

    std::size_t created{};
    unsigned recorded{};

private:
    struct Image final : pirates::Win32D3d9Surface {
        explicit Image(vk::Image value) : handle(value) {}
        vk::Image handle;
    };

    const vk::raii::CommandBuffer& command_;
    std::array<vk::Image, 2> images_;
    const StretchRectSurface layout_;
};

void record_guest_copy(const vk::raii::CommandBuffer& command, vk::Image source, vk::Image destination,
                             StretchRectSurface surface) {
    constexpr std::uint32_t base = 0x00700000;
    constexpr std::uint32_t parameters = base + 0x100;
    constexpr std::uint32_t device_out = base + 0x180;
    constexpr std::uint32_t source_out = device_out + 4;
    constexpr std::uint32_t destination_out = device_out + 8;
    constexpr std::uint32_t rectangle = base + 0x190;
    constexpr std::uint32_t return_address = 0x00401234;
    constexpr std::uint32_t arena_offset = 0x1000;
    constexpr std::uint32_t arena_size = 0x7000;
    std::array<std::byte, arena_offset + arena_size> bytes{};
    const std::array<pirates::X86MemoryRegion, 1> regions{{{base, bytes}}};
    const pirates::X86Memory memory(regions);
    auto backend = std::make_shared<GuestStretchBackend>(command, source, destination, surface);
    auto d3d9 = std::make_shared<pirates::Win32D3d9>(base + arena_offset, arena_size, backend);
    pirates::Win32Thunks thunks(std::filesystem::current_path(), {}, {}, {.d3d9 = d3d9});
    const auto put = [&](std::uint32_t address, std::uint32_t value) {
        std::memcpy(memory.write(address, sizeof(value)).data(), &value, sizeof(value));
    };
    const auto get = [&](std::uint32_t address) {
        std::uint32_t value{};
        std::memcpy(&value, memory.read(address, sizeof(value)).data(), sizeof(value));
        return value;
    };
    const auto call = [&](std::uint32_t entry, std::initializer_list<std::uint32_t> args) {
        put(base, return_address);
        auto stack_end = base + 4;
        for (const auto value : args) {
            put(stack_end, value);
            stack_end += 4;
        }
        pirates::X86ThreadState cpu{.esp = base, .eip = entry};
        require(thunks.invoke(cpu, memory) && cpu.eip == return_address && cpu.esp == stack_end,
                "Guest D3D9 thunk did not complete stdcall");
        return cpu.eax;
    };
    const auto method = [&](std::uint32_t object, std::uint32_t slot) { return get(get(object) + slot * 4); };

    const auto factory = call(pirates::Win32D3d9::imports().front().guest_address, {32});
    require(factory != 0, "Guest Direct3DCreate9 failed");
    put(parameters + 32, 1); // D3DPRESENT_PARAMETERS.Windowed in the x86 layout.
    require(call(method(factory, 16), {factory, 0, 1, 0, 0, parameters, device_out}) == 0,
            "Guest CreateDevice failed");
    const auto device = get(device_out);
    const bool depth = surface.plain_depth_stencil;
    const std::uint32_t format = depth ? 75u : 21u;
    const std::uint32_t create = depth ? 29u : 28u;
    for (const auto address : {source_out, destination_out}) {
        require(call(method(device, create), {device, size.width, size.height, format, 0, 0, 0, address, 0}) == 0,
                "Guest D3D9 surface creation failed");
    }
    put(rectangle + 8, size.width);
    put(rectangle + 12, size.height);
    constexpr auto inset = rectangle + 16;
    put(inset, 1);
    put(inset + 4, 1);
    put(inset + 8, 3);
    put(inset + 12, 3);
    require(call(method(device, 34), {device, get(source_out), rectangle, get(destination_out),
                                      depth ? 0u : inset, depth ? 0u : 1u}) == 0 &&
            backend->created == 2 && backend->recorded == 1, "Guest StretchRect did not reach Vulkan recording");
    for (const auto object : {get(source_out), get(destination_out), device, factory}) {
        require(call(method(object, 2), {object}) == 0, "Guest D3D9 object was not released");
    }
}
#endif

void submit_and_wait(const vk::raii::CommandBuffer& command, const vk::raii::Device& device,
                     std::uint32_t family) {
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo submit{.commandBuffer = *command};
    device.getQueue(family, 0).submit2(vk::SubmitInfo2{
        .commandBufferInfoCount = 1, .pCommandBufferInfos = &submit,
    }, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("StretchRect readback timed out");
    }
}

void check_gpu_copy(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family,
                    vk::Format format, vk::FormatFeatureFlags features) {
    const StretchRectSurface surface{
        .format = format, .extent = size, .usage = depth_usage, .features = features, .plain_depth_stencil = true,
    };
    const auto plan = plan_stretch_rect(surface, surface, {.source = ColorBlitRect{{0, 0}, {4, 4}}});
    const auto memory_types = physical.getMemoryProperties();
    const auto source = make_image(device, memory_types, format);
    const auto destination = make_image(device, memory_types, format);
    const auto upload = make_buffer(device, memory_types, vk::BufferUsageFlagBits::eTransferSrc);
    const auto readback = make_buffer(device, memory_types, vk::BufferUsageFlagBits::eTransferDst);

    Planes input{};
    const bool floating = format == vk::Format::eD32SfloatS8Uint;
    for (std::size_t index = 0; index < texels; ++index) {
        input.depth[index] = floating ? std::bit_cast<std::uint32_t>(static_cast<float>(index) / 16.0f)
                                     : 0x00123456u + static_cast<std::uint32_t>(index) * 0x00011223u;
        input.stencil[index] = static_cast<std::uint8_t>(7 + index * 13);
    }
    std::memcpy(upload.memory.mapMemory(0, sizeof(input)), &input, sizeof(input));
    upload.memory.unmapMemory();

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(command, *source.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                  Stage::eCopy, Access::eTransferWrite);
    command.copyBufferToImage(*upload.buffer, *source.image, Layout::eTransferDstOptimal, transfer_regions);
    image_barrier(command, *destination.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                  Stage::eClear, Access::eTransferWrite);
    command.clearDepthStencilImage(*destination.image, Layout::eTransferDstOptimal,
                                    vk::ClearDepthStencilValue{.depth = 0.99f, .stencil = 0xfe}, depth_range);
    image_barrier(command, *source.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
                  Stage::eCopy, Access::eTransferWrite, Stage::eCopy, Access::eTransferRead);
    image_barrier(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferDstOptimal,
                  Stage::eClear, Access::eTransferWrite, stretch_rect_destination_stage(plan), Access::eTransferWrite);
#ifdef PIRATES_TEST_D3D9_GUEST
    const bool guest_copy = format == vk::Format::eD24UnormS8Uint;
    if (guest_copy) {
        record_guest_copy(command, *source.image, *destination.image, surface);
    }
#else
    constexpr bool guest_copy = false;
#endif
    if (!guest_copy) {
        require(record_stretch_rect(command, plan, *source.image, *destination.image),
                "Depth/stencil copy recorded no work");
    }
    image_barrier(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
                  Stage::eCopy, Access::eTransferWrite, Stage::eCopy, Access::eTransferRead);
    command.copyImageToBuffer(*destination.image, Layout::eTransferSrcOptimal, *readback.buffer, transfer_regions);
    submit_and_wait(command, device, family);

    Planes observed{};
    std::memcpy(&observed, readback.memory.mapMemory(0, sizeof(observed)), sizeof(observed));
    readback.memory.unmapMemory();
    const auto depth_mask = floating ? 0xffffffffu : 0x00ffffffu;
    for (std::size_t index = 0; index < texels; ++index) {
        if ((observed.depth[index] & depth_mask) != input.depth[index] || observed.stencil[index] != input.stencil[index]) {
            throw std::runtime_error(std::format("StretchRect {} depth/stencil mismatch at texel {}", vk::to_string(format), index));
        }
    }
    std::printf("PASS: %sStretchRect copied all 16 depth and stencil values exactly for %s\n",
                guest_copy ? "Guest D3D9 " : "", vk::to_string(format).c_str());
}

#ifdef PIRATES_TEST_D3D9_GUEST
void check_guest_color_copy(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                            std::uint32_t family, vk::FormatFeatureFlags features) {
    constexpr auto format = vk::Format::eB8G8R8A8Unorm;
    constexpr auto usage = Usage::eColorAttachment | Usage::eTransferSrc | Usage::eTransferDst;
    constexpr vk::ImageSubresourceRange range{.aspectMask = Aspect::eColor, .levelCount = 1, .layerCount = 1};
    constexpr std::array pixels{0xff112253u, 0xff346578u, 0xff459abcu, 0xff701139u};
    const auto types = physical.getMemoryProperties();
    const auto source = make_image(device, types, format, usage);
    const auto destination = make_image(device, types, format, usage);
    const auto upload = make_buffer(device, types, vk::BufferUsageFlagBits::eTransferSrc);
    const auto readback = make_buffer(device, types, vk::BufferUsageFlagBits::eTransferDst);
    std::array<std::uint32_t, texels> original{};
    for (std::size_t y = 0; y < size.height; ++y) {
        for (std::size_t x = 0; x < size.width; ++x) {
            original[y * size.width + x] = pixels[(y / 2) * 2 + x / 2];
        }
    }
    std::memcpy(upload.memory.mapMemory(0, sizeof(original)), original.data(), sizeof(original));
    upload.memory.unmapMemory();
    const std::array region{vk::BufferImageCopy{
        .imageSubresource = {.aspectMask = Aspect::eColor, .layerCount = 1},
        .imageExtent = {size.width, size.height, 1},
    }};
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(command, *source.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                  Stage::eCopy, Access::eTransferWrite, range);
    command.copyBufferToImage(*upload.buffer, *source.image, Layout::eTransferDstOptimal, region);
    image_barrier(command, *destination.image, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                  Stage::eClear, Access::eTransferWrite, range);
    command.clearColorImage(*destination.image, Layout::eTransferDstOptimal, vk::ClearColorValue{.float32 = {}}, range);
    image_barrier(command, *source.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
                  Stage::eCopy, Access::eTransferWrite, Stage::eBlit, Access::eTransferRead, range);
    image_barrier(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferDstOptimal,
                  Stage::eClear, Access::eTransferWrite, Stage::eBlit, Access::eTransferWrite, range);
    record_guest_copy(command, *source.image, *destination.image, {format, size, usage, features});
    image_barrier(command, *destination.image, Layout::eTransferDstOptimal, Layout::eTransferSrcOptimal,
                  Stage::eBlit, Access::eTransferWrite, Stage::eCopy, Access::eTransferRead, range);
    command.copyImageToBuffer(*destination.image, Layout::eTransferSrcOptimal, *readback.buffer, region);
    submit_and_wait(command, device, family);

    std::array<std::uint32_t, texels> observed{};
    std::memcpy(observed.data(), readback.memory.mapMemory(0, sizeof(observed)), sizeof(observed));
    readback.memory.unmapMemory();
    for (std::size_t y = 0; y < size.height; ++y) {
        for (std::size_t x = 0; x < size.width; ++x) {
            const auto expected = x > 0 && x < 3 && y > 0 && y < 3 ? pixels[(y - 1) * 2 + x - 1] : 0u;
            require(observed[y * size.width + x] == expected, "Guest StretchRect changed the wrong color texel");
        }
    }
    std::puts("PASS: Guest D3D9 StretchRect scaled all four BGRA texels and preserved the 12 border texels");
}
#endif

void verify_gpu(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    bool tested = false;
#ifdef PIRATES_TEST_D3D9_GUEST
    bool guest_color = false;
#endif
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (physical.getProperties().apiVersion < VK_API_VERSION_1_3 ||
            !physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>()
                 .get<vk::PhysicalDeviceVulkan13Features>().synchronization2) {
            continue;
        }
        const auto families = physical.getQueueFamilyProperties();
        for (std::uint32_t family = 0; family < families.size(); ++family) {
            if (!families[family].queueCount || !(families[family].queueFlags & vk::QueueFlagBits::eGraphics)) {
                continue;
            }
            const auto device = create_device(physical, family);
            for (const auto format : {vk::Format::eD24UnormS8Uint, vk::Format::eD32SfloatS8Uint}) {
                const auto features = physical.getFormatProperties(format).optimalTilingFeatures;
                if ((features & depth_features) == depth_features) {
                    check_gpu_copy(physical, device, family, format, features);
                    tested = true;
                }
            }
#ifdef PIRATES_TEST_D3D9_GUEST
            constexpr auto required_color =
                Feature::eColorAttachment | Feature::eTransferSrc | Feature::eTransferDst |
                Feature::eBlitSrc | Feature::eBlitDst;
            const auto color = physical.getFormatProperties(vk::Format::eB8G8R8A8Unorm).optimalTilingFeatures;
            if ((color & required_color) == required_color) {
                check_guest_color_copy(physical, device, family, color);
                guest_color = true;
            }
#endif
            break;
        }
    }
    require(tested, "No Vulkan 1.3 graphics device supports combined depth/stencil transfers");
#ifdef PIRATES_TEST_D3D9_GUEST
    require(guest_color, "No Vulkan 1.3 graphics device supports guest BGRA color blits");
#endif
}

} // namespace

int main() {
    try {
        check_planning();
        VulkanValidationLog validation;
        verify_gpu(validation);
        validation.require_clean();
        std::puts("PASS: StretchRect surface validation and Vulkan dispatch");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
