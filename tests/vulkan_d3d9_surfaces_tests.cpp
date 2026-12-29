#include "vulkan_d3d9_surfaces.hpp"
#include "vulkan_smoke.hpp"
#include "x86_abi.hpp"

#include <d3d9.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates;
using namespace pirates::smoke;
using Access = vk::AccessFlagBits2;
using Stage = vk::PipelineStageFlagBits2;
using Layout = vk::ImageLayout;

constexpr vk::Extent2D output_size{4, 4};
using Pixels = std::array<std::uint32_t, output_size.width * output_size.height>;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::optional<VulkanD3d9Blit> guest_blits(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                        const std::shared_ptr<VulkanValidationLog>& owning_bridge_validation = {}) {
    constexpr std::uint32_t base = 0x00700000;
    constexpr std::uint32_t parameters = base + 0x100;
    constexpr std::uint32_t device_out = base + 0x180;
    constexpr std::uint32_t source_out = device_out + 4;
    constexpr std::uint32_t destination_out = device_out + 8;
    constexpr std::uint32_t rectangle = base + 0x190;
    constexpr std::uint32_t alias_source = rectangle + 16;
    constexpr std::uint32_t return_address = 0x00401234;
    constexpr std::uint32_t arena_offset = 0x1000;
    constexpr std::uint32_t arena_size = 0x7000;
    std::array<std::byte, arena_offset + arena_size> bytes{};
    const std::array<X86MemoryRegion, 1> regions{{{base, bytes}}};
    const X86Memory memory(regions);

    std::optional<VulkanD3d9Blit> queued;
    unsigned scheduled{};
    const auto capture = [&](VulkanD3d9Blit blit) -> std::uint32_t {
        require(blit.source->description().format == vk::Format::eB8G8R8A8Unorm &&
                    blit.source->description().extent == vk::Extent2D{1, 1} &&
                    blit.destination->description().extent == output_size &&
                    blit.source_layout == Layout::eTransferSrcOptimal &&
                    blit.destination_layout == Layout::eTransferDstOptimal,
                "D3D9 backend lost scheduled surface metadata or layouts");
        if (++scheduled == 1) {
            return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
        }
        require(!queued, "Received an unexpected guest StretchRect");
        queued.emplace(std::move(blit));
        return S_OK;
    };
    auto bridge = owning_bridge_validation
        ? make_vulkan_d3d9_bridge(base + arena_offset, arena_size, owning_bridge_validation)
        : std::make_shared<Win32D3d9>(base + arena_offset, arena_size,
                                     std::make_shared<VulkanD3d9Surfaces>(physical, device, capture));
    Win32Thunks thunks(std::filesystem::current_path(), {}, {}, {.d3d9 = std::move(bridge)});

    const auto put = [&](std::uint32_t address, std::uint32_t value) {
        x86_abi::write32(memory.write(address, 4), 0, value);
    };
    const auto get = [&](std::uint32_t address) { return x86_abi::read32(memory.read(address, 4)); };
    const auto call = [&](std::uint32_t entry, std::initializer_list<std::uint32_t> args) {
        put(base, return_address);
        auto stack_end = base + 4;
        for (const auto value : args) {
            put(stack_end, value);
            stack_end += 4;
        }
        X86ThreadState cpu{.esp = base, .eip = entry};
        require(thunks.invoke(cpu, memory) && cpu.eip == return_address && cpu.esp == stack_end,
                "D3D9 guest stdcall did not finish");
        return cpu.eax;
    };
    const auto method = [&](std::uint32_t object, std::uint32_t slot) { return get(get(object) + slot * 4); };
    const auto factory = call(Win32D3d9::imports().front().guest_address, {32});
    require(factory != 0, "Guest Direct3DCreate9 failed");
    put(parameters + 32, 1); // x86 D3DPRESENT_PARAMETERS.Windowed
    require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, 0, parameters, device_out}) == S_OK,
            "Guest CreateDevice failed");
    const auto guest_device = get(device_out);
    const auto create = method(guest_device, 28); // IDirect3DDevice9::CreateRenderTarget
    require(call(create, {guest_device, 1, 1, D3DFMT_X8R8G8B8, 0, 0, 0, source_out, 0}) ==
                static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE) && !get(source_out),
            "D3D9 adapter did not report the unsupported surface format");
    require(call(create, {guest_device, 1, 1, D3DFMT_A8R8G8B8, 0, 0, 0, source_out, 0}) == S_OK &&
                call(create, {guest_device, output_size.width, output_size.height, D3DFMT_A8R8G8B8,
                              0, 0, 0, destination_out, 0}) == S_OK,
            "Guest surface creation did not allocate persistent Vulkan images");
    const auto source = get(source_out);
    const auto destination = get(destination_out);

    put(rectangle, 1);
    put(rectangle + 4, 1);
    put(rectangle + 8, 3);
    put(rectangle + 12, 3);
    const auto stretch = method(guest_device, 34);
    const auto first = call(stretch, {guest_device, source, 0, destination, rectangle, D3DTEXF_POINT});
    const auto second = call(stretch, {guest_device, source, 0, destination, rectangle, D3DTEXF_POINT});
    if (owning_bridge_validation) {
        put(alias_source + 8, 2);
        put(alias_source + 12, 2);
        require(first == S_OK && second == S_OK &&
                    call(stretch, {guest_device, destination, alias_source, destination, rectangle, D3DTEXF_POINT}) == S_OK &&
                    call(stretch, {guest_device, destination, 0, source, 0, D3DTEXF_POINT}) == S_OK,
                "Guest StretchRect did not submit first-use, repeated, in-place, and reversed Vulkan transfers");
        // The bridge must destroy the still-live guest surfaces before its device.
    } else {
        require(first == static_cast<std::uint32_t>(D3DERR_DEVICELOST) && second == S_OK &&
                    scheduled == 2 && queued.has_value(),
                "Guest StretchRect did not preserve the scheduler result");
        for (const auto object : {source, destination, guest_device, factory}) {
            require(call(method(object, 2), {object}) == 0, "Guest COM surface was not released");
        }
    }
    return queued;
}

void image_barrier(const vk::raii::CommandBuffer& command, const VulkanSurface& surface, Layout before, Layout after,
                   vk::PipelineStageFlags2 source, vk::AccessFlags2 source_access,
                   vk::PipelineStageFlags2 destination, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source, .srcAccessMask = source_access, .dstStageMask = destination,
        .dstAccessMask = destination_access, .oldLayout = before, .newLayout = after,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = surface.image(), .subresourceRange = surface.range(),
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

void verify_gpu(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family,
                const std::shared_ptr<VulkanValidationLog>& validation) {
    static_cast<void>(guest_blits(physical, device, validation));
    auto blit = *guest_blits(physical, device);
    // The bridge and backend have been destroyed; only scheduled work owns the images.
    vk::raii::DeviceMemory storage{nullptr};
    const auto readback = device.createBuffer({.size = sizeof(Pixels), .usage = vk::BufferUsageFlagBits::eTransferDst});
    const auto required = readback.getMemoryRequirements();
    const auto memory = physical.getMemoryProperties();
    constexpr auto host_flags = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    for (std::uint32_t type = 0; type < memory.memoryTypeCount; ++type) {
        if ((required.memoryTypeBits & (1u << type)) && (memory.memoryTypes[type].propertyFlags & host_flags) == host_flags) {
            storage = device.allocateMemory({.allocationSize = required.size, .memoryTypeIndex = type});
            break;
        }
    }
    require(static_cast<bool>(*storage), "No host-coherent storage for D3D9 Vulkan readback");
    readback.bindMemory(*storage, 0);

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 2});
    const auto& command = commands.front();
    const auto submit = [&](const vk::raii::CommandBuffer& buffer) {
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo info{.commandBuffer = *buffer};
        device.getQueue(family, 0).submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &info}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("Guest D3D9 fixture submission timed out");
        }
    };
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    for (const auto* surface : {blit.source.get(), blit.destination.get()}) {
        image_barrier(command, *surface, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                      Stage::eClear, Access::eTransferWrite);
    }
    command.clearColorImage(blit.source->image(), Layout::eTransferDstOptimal,
                            vk::ClearColorValue{.float32 = std::array{0.0f, 1.0f, 1.0f, 1.0f}}, blit.source->range());
    command.clearColorImage(blit.destination->image(), Layout::eTransferDstOptimal,
                            vk::ClearColorValue{.float32 = {}}, blit.destination->range());
    for (const auto* surface : {blit.source.get(), blit.destination.get()}) {
        image_barrier(command, *surface, Layout::eTransferDstOptimal, Layout::eGeneral,
                      Stage::eClear, Access::eTransferWrite, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
    }
    command.end();
    submit(command);

    const auto destination = blit.destination;
    VulkanD3d9TransferQueue transfer(device, family);
    require(transfer.submit(std::move(blit), true, true) == S_OK, "Guest StretchRect did not submit Vulkan work");
    const auto& copy = commands.back();
    copy.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(copy, *destination, Layout::eGeneral, Layout::eTransferSrcOptimal,
                  Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
    constexpr vk::BufferImageCopy region{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {output_size.width, output_size.height, 1},
    };
    copy.copyImageToBuffer(destination->image(), Layout::eTransferSrcOptimal, *readback, region);
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    copy.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    copy.end();
    submit(copy);

    Pixels pixels{};
    std::memcpy(pixels.data(), storage.mapMemory(0, sizeof(pixels)), sizeof(pixels));
    storage.unmapMemory();
    for (std::size_t y = 0; y < output_size.height; ++y) {
        for (std::size_t x = 0; x < output_size.width; ++x) {
            const auto expected = x > 0 && x < 3 && y > 0 && y < 3 ? 0xff00ffffu : 0u;
            require(pixels[y * output_size.width + x] == expected, "Scheduled guest blit changed the wrong Vulkan texel");
        }
    }
}

void run(const std::shared_ptr<VulkanValidationLog>& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, validation.get());
    const auto messenger = validation->watch(instance);
    constexpr auto required = vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eTransferSrc |
                              vk::FormatFeatureFlagBits::eTransferDst | vk::FormatFeatureFlagBits::eBlitSrc |
                              vk::FormatFeatureFlagBits::eBlitDst;
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        const auto features = physical.getFormatProperties(vk::Format::eB8G8R8A8Unorm).optimalTilingFeatures;
        if (adapter && (features & required) == required) {
            const auto device = create_device(physical, adapter->queue_family);
            verify_gpu(physical, device, adapter->queue_family, validation);
            return;
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics adapter supports the guest D3D9 color blit");
}

} // namespace

int main() {
    try {
        const auto validation = std::make_shared<VulkanValidationLog>();
        run(validation);
        validation->require_clean();
        std::puts("PASS: owned D3D9 bridge submitted guest blits, cleaned up live surfaces, and matched Vulkan readback");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
