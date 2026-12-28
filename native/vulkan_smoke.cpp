#include "vulkan_smoke.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

static_assert(sizeof(void*) == 8, "The native target requires a 64-bit host.");

namespace pirates::smoke {

std::optional<GraphicsAdapter> find_graphics_queue(const vk::raii::PhysicalDevice& device,
                                                   vk::SurfaceKHR surface) {
    const auto properties = device.getProperties();
    if (properties.apiVersion < VK_API_VERSION_1_3 ||
        properties.deviceType == vk::PhysicalDeviceType::eCpu) {
        return std::nullopt;
    }

    const auto features =
        device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
    if (!features.get<vk::PhysicalDeviceVulkan13Features>().synchronization2) {
        return std::nullopt;
    }

    const auto queues = device.getQueueFamilyProperties();
    for (std::uint32_t index = 0; index < queues.size(); ++index) {
        if (queues[index].queueCount && (queues[index].queueFlags & vk::QueueFlagBits::eGraphics)) {
            if (!surface || device.getSurfaceSupportKHR(index, surface)) {
                return GraphicsAdapter{properties, index};
            }
        }
    }
    return std::nullopt;
}

static std::uint32_t readback_memory_type(const vk::raii::PhysicalDevice& device, std::uint32_t allowed) {
    constexpr auto required = vk::MemoryPropertyFlagBits::eHostVisible |
                              vk::MemoryPropertyFlagBits::eHostCoherent;
    const auto memory = device.getMemoryProperties();
    for (std::uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if ((allowed & (1u << index)) && (memory.memoryTypes[index].propertyFlags & required) == required) {
            return index;
        }
    }
    throw std::runtime_error("No host-coherent memory type compatible with the smoke-test buffer");
}

vk::raii::Device create_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                               std::span<const char* const> extensions) {
    constexpr float priority = 1.0f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const vk::PhysicalDeviceVulkan13Features features{.synchronization2 = VK_TRUE};
    return physical.createDevice(vk::DeviceCreateInfo{
        .pNext = &features,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = static_cast<std::uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    });
}

static void verify_queue(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    const auto device = create_device(physical, family);
    const auto queue = device.getQueue(family, 0);

    constexpr std::uint32_t pattern = 0x13579BDF;
    std::array<std::uint32_t, 64> actual{};
    constexpr vk::DeviceSize size = sizeof(actual);
    vk::raii::DeviceMemory memory{nullptr};
    const vk::raii::Buffer buffer{device, vk::BufferCreateInfo{
        .size = size,
        .usage = vk::BufferUsageFlagBits::eTransferDst,
    }};
    const auto requirements = buffer.getMemoryRequirements();
    memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = readback_memory_type(physical, requirements.memoryTypeBits),
    });
    buffer.bindMemory(*memory, 0);

    const auto pool = device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = *pool,
        .commandBufferCount = 1,
    });
    const auto& command = commands.front();
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    command.fillBuffer(*buffer, 0, size, pattern);
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    command.end();

    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo command_info{.commandBuffer = *command};
    const vk::SubmitInfo2 submit{.commandBufferInfoCount = 1, .pCommandBufferInfos = &command_info};
    queue.submit2(submit, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Vulkan queue submission timed out");
    }

    const auto data = memory.mapMemory(0, size);
    std::memcpy(actual.data(), data, size);
    memory.unmapMemory();
    if (!std::ranges::all_of(actual, [](std::uint32_t word) { return word == pattern; })) {
        throw std::runtime_error("Vulkan readback did not match the submitted pattern");
    }
}

vk::raii::Instance create_instance(const vk::raii::Context& context,
                                   std::span<const char* const> extensions) {
    if (context.enumerateInstanceVersion() < VK_API_VERSION_1_3) {
        throw std::runtime_error("Vulkan 1.3 or newer loader required");
    }

    const vk::ApplicationInfo application{
        .pApplicationName = "Pirates Vulkan Smoke Test",
        .apiVersion = VK_API_VERSION_1_3,
    };
    return context.createInstance(vk::InstanceCreateInfo{
        .pApplicationInfo = &application,
        .enabledExtensionCount = static_cast<std::uint32_t>(extensions.size()),
        .ppEnabledExtensionNames = extensions.data(),
    });
}

} // namespace pirates::smoke

int main(int argc, char* argv[]) {
    try {
        const bool present = argc == 2 && std::string_view(argv[1]) == "--present";
        if (argc != 1 && !present) {
            std::fprintf(stderr, "Usage: PiratesVulkanSmoke [--present]\n");
            return 2;
        }

        const vk::raii::Context context;
        if (present) {
#ifdef _WIN32
            pirates::smoke::run_presentation(context);
            return 0;
#else
            throw std::runtime_error("The swapchain smoke test requires Windows");
#endif
        }

        const auto instance = pirates::smoke::create_instance(context);
        for (const auto& device : instance.enumeratePhysicalDevices()) {
            if (const auto adapter = pirates::smoke::find_graphics_queue(device)) {
                pirates::smoke::verify_queue(device, adapter->queue_family);
                std::printf("PASS: 64-bit Vulkan 1.3 queue submission and readback on %s\n",
                            adapter->properties.deviceName.data());
                return 0;
            }
        }
        throw std::runtime_error("No Vulkan 1.3 hardware graphics queue with synchronization2 found");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Vulkan smoke test failed: %s\n", error.what());
        return 1;
    }
}
