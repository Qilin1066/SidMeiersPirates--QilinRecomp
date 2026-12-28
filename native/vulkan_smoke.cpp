#include <vulkan/vulkan_raii.hpp>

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

namespace {

struct GraphicsAdapter {
    vk::PhysicalDeviceProperties properties;
    std::uint32_t queue_family;
};

std::optional<GraphicsAdapter> find_graphics_queue(const vk::raii::PhysicalDevice& device,
                                                   vk::SurfaceKHR surface = {}) {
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

std::uint32_t readback_memory_type(const vk::raii::PhysicalDevice& device, std::uint32_t allowed) {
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
                               std::span<const char* const> extensions = {}) {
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

void verify_queue(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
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
                                   std::span<const char* const> extensions = {}) {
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

#ifdef _WIN32

class PresentationWindow {
public:
    PresentationWindow()
        : window_(CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Pirates Vulkan presentation test",
                                  WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 400, 275,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr)) {
        if (!window_) {
            throw std::runtime_error("Could not create the Win32 presentation window");
        }
        ShowWindow(window_, SW_SHOWNOACTIVATE);
    }

    PresentationWindow(const PresentationWindow&) = delete;
    PresentationWindow& operator=(const PresentationWindow&) = delete;
    ~PresentationWindow() { DestroyWindow(window_); }

    vk::raii::SurfaceKHR create_surface(const vk::raii::Instance& instance) const {
        return instance.createWin32SurfaceKHR(vk::Win32SurfaceCreateInfoKHR{
            .hinstance = GetModuleHandleW(nullptr),
            .hwnd = window_,
        });
    }

private:
    HWND window_;
};

vk::SwapchainCreateInfoKHR swapchain_info(const vk::raii::PhysicalDevice& physical,
                                         vk::SurfaceKHR surface) {
    const auto caps = physical.getSurfaceCapabilitiesKHR(surface);
    if (!(caps.supportedUsageFlags & vk::ImageUsageFlagBits::eTransferDst)) {
        throw std::runtime_error("The presentation surface does not support transfer clears");
    }
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) {
        throw std::runtime_error("The presentation window has no drawable area");
    }

    const auto formats = physical.getSurfaceFormatsKHR(surface);
    if (formats.empty()) {
        throw std::runtime_error("The presentation surface has no formats");
    }
    const auto preferred = std::ranges::find_if(formats, [](const auto& format) {
        return format.format == vk::Format::eB8G8R8A8Unorm &&
               format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear;
    });
    const auto format = preferred == formats.end() ? formats.front() : *preferred;
    constexpr std::array alpha_modes{vk::CompositeAlphaFlagBitsKHR::eOpaque,
                                     vk::CompositeAlphaFlagBitsKHR::ePreMultiplied,
                                     vk::CompositeAlphaFlagBitsKHR::ePostMultiplied,
                                     vk::CompositeAlphaFlagBitsKHR::eInherit};
    const auto alpha = std::ranges::find_if(alpha_modes, [&](auto mode) {
        return static_cast<bool>(caps.supportedCompositeAlpha & mode);
    });
    if (alpha == alpha_modes.end()) {
        throw std::runtime_error("The presentation surface has no supported alpha mode");
    }

    return vk::SwapchainCreateInfoKHR{
        .surface = surface,
        .minImageCount = caps.minImageCount,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = caps.currentExtent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eTransferDst,
        .preTransform = caps.currentTransform,
        .compositeAlpha = *alpha,
        .presentMode = vk::PresentModeKHR::eFifo,
        .clipped = VK_TRUE,
    };
}

void record_clear(const vk::raii::CommandBuffer& command, vk::Image image) {
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const vk::ImageMemoryBarrier2 to_clear{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    const vk::ImageMemoryBarrier2 to_present{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::ePresentSrcKHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    const vk::ClearColorValue color{.float32 = std::array{0.0f, 0.22f, 0.38f, 1.0f}};
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_clear});
    command.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, color, range);
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present});
    command.end();
}

void verify_presentation(const vk::raii::PhysicalDevice& physical, std::uint32_t family,
                         vk::SurfaceKHR surface) {
    constexpr std::array extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const auto device = create_device(physical, family, extensions);
    const auto queue = device.getQueue(family, 0);
    const auto swapchain = device.createSwapchainKHR(swapchain_info(physical, surface));
    const auto images = swapchain.getImages();
    const auto acquired = device.createSemaphore({});
    const auto ready = device.createSemaphore({});
    const auto pool = device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = *pool,
        .commandBufferCount = 1,
    });
    const auto [acquired_result, image_index] = swapchain.acquireNextImage(5'000'000'000, *acquired);
    if (acquired_result != vk::Result::eSuccess && acquired_result != vk::Result::eSuboptimalKHR) {
        throw std::runtime_error("Timed out acquiring a swapchain image");
    }
    const auto& command = commands.front();
    record_clear(command, images.at(image_index));
    const vk::SemaphoreSubmitInfo wait{
        .semaphore = *acquired,
        .stageMask = vk::PipelineStageFlagBits2::eAllTransfer,
    };
    const vk::SemaphoreSubmitInfo signal{
        .semaphore = *ready,
        .stageMask = vk::PipelineStageFlagBits2::eAllCommands,
    };
    const vk::CommandBufferSubmitInfo command_info{.commandBuffer = *command};
    queue.submit2(vk::SubmitInfo2{
        .waitSemaphoreInfoCount = 1,
        .pWaitSemaphoreInfos = &wait,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &command_info,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &signal,
    });
    try {
        const auto result = queue.presentKHR(vk::PresentInfoKHR{
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &*ready,
            .swapchainCount = 1,
            .pSwapchains = &*swapchain,
            .pImageIndices = &image_index,
        });
        if (result != vk::Result::eSuccess && result != vk::Result::eSuboptimalKHR) {
            throw std::runtime_error("The presentation request failed");
        }
    } catch (...) {
        queue.waitIdle();
        throw;
    }
    queue.waitIdle();
}

void run_presentation(const vk::raii::Context& context) {
    constexpr std::array extensions{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    const PresentationWindow window;
    const auto instance = create_instance(context, extensions);
    const auto surface = window.create_surface(instance);
    for (const auto& device : instance.enumeratePhysicalDevices()) {
        const auto device_extensions = device.enumerateDeviceExtensionProperties();
        const auto supports_swapchain = std::ranges::any_of(device_extensions, [](const auto& extension) {
            return std::string_view(extension.extensionName.data()) == VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        });
        if (!supports_swapchain) {
            continue;
        }
        if (const auto adapter = find_graphics_queue(device, *surface)) {
            verify_presentation(device, adapter->queue_family, *surface);
            std::printf("PASS: 64-bit Vulkan 1.3 Win32 swapchain presentation on %s\n",
                        adapter->properties.deviceName.data());
            return;
        }
    }
    throw std::runtime_error("No Vulkan 1.3 hardware graphics queue can present to the Win32 surface");
}

#endif

} // namespace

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
            run_presentation(context);
            return 0;
#else
            throw std::runtime_error("The swapchain smoke test requires Windows");
#endif
        }

        const auto instance = create_instance(context);
        for (const auto& device : instance.enumeratePhysicalDevices()) {
            if (const auto adapter = find_graphics_queue(device)) {
                verify_queue(device, adapter->queue_family);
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
