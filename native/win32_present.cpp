#include "win32_swapchain.hpp"
#include "vulkan_wsi.hpp"

#include <algorithm>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pirates::smoke {
namespace {

constexpr auto color_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor,
    .levelCount = 1,
    .layerCount = 1,
};
constexpr std::uint64_t fence_timeout_ns = 5'000'000'000;

bool includes(const std::vector<vk::ExtensionProperties>& properties, std::string_view name) {
    return std::ranges::any_of(properties, [name](const auto& extension) {
        return std::string_view(extension.extensionName.data()) == name;
    });
}

constexpr std::array maintenance_extensions{
    VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME,
};

struct Adapter {
    vk::raii::PhysicalDevice physical;
    GraphicsAdapter graphics;
    bool present_fences;
};

Adapter select_adapter(const vk::raii::Instance& instance, vk::SurfaceKHR surface, bool maintenance) {
    auto devices = instance.enumeratePhysicalDevices();
    for (auto& device : devices) {
        const auto extensions = device.enumerateDeviceExtensionProperties();
        if (!includes(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            continue;
        }
        const auto graphics = find_graphics_queue(device, surface);
        const auto base_features =
            device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan13Features>();
        if (!graphics || !base_features.get<vk::PhysicalDeviceVulkan13Features>().dynamicRendering) {
            continue;
        }
        bool present_fences = false;
        if (maintenance && includes(extensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
            const auto features = device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                       vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT>();
            present_fences = features.get<vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT>().swapchainMaintenance1;
        }
        return {std::move(device), *graphics, present_fences};
    }
    throw std::runtime_error("No Vulkan 1.3 hardware graphics queue with dynamic rendering can present to Win32");
}

vk::raii::Device make_device(const Adapter& adapter) {
    constexpr float priority = 1.0f;
    constexpr std::array extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME};
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = adapter.graphics.queue_family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{.swapchainMaintenance1 = VK_TRUE};
    const vk::PhysicalDeviceVulkan13Features features{
        .pNext = adapter.present_fences ? &maintenance : nullptr,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE,
    };
    return adapter.physical.createDevice(vk::DeviceCreateInfo{
        .pNext = &features,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = adapter.present_fences ? 2u : 1u,
        .ppEnabledExtensionNames = extensions.data(),
    });
}

std::optional<vk::SwapchainCreateInfoKHR> swapchain_info(const vk::raii::PhysicalDevice& physical,
                                                        vk::SurfaceKHR surface, vk::Extent2D window,
                                                        std::uint32_t frames_in_flight) {
    const auto caps = physical.getSurfaceCapabilitiesKHR(surface);
    if (!window.width || !window.height || !caps.maxImageExtent.width || !caps.maxImageExtent.height) {
        return std::nullopt;
    }
    auto extent = caps.currentExtent;
    if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
        extent = vk::Extent2D{
            std::clamp(window.width, caps.minImageExtent.width, caps.maxImageExtent.width),
            std::clamp(window.height, caps.minImageExtent.height, caps.maxImageExtent.height),
        };
    }
    if (!extent.width || !extent.height) {
        return std::nullopt;
    }
    if (!(caps.supportedUsageFlags & vk::ImageUsageFlagBits::eColorAttachment)) {
        throw std::runtime_error("The presentation surface does not support color attachments");
    }

    const auto formats = physical.getSurfaceFormatsKHR(surface);
    if (formats.empty()) {
        throw std::runtime_error("The presentation surface has no formats");
    }
    const auto preferred = std::ranges::find_if(formats, [](const auto& format) {
        return format.format == vk::Format::eB8G8R8A8Unorm && format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear;
    });
    auto format = preferred == formats.end() ? formats.front() : *preferred;
    if (format.format == vk::Format::eUndefined) {
        format.format = vk::Format::eB8G8R8A8Unorm;
    }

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
    auto images = std::max(caps.minImageCount, frames_in_flight + 1);
    if (caps.maxImageCount) {
        images = std::min(images, caps.maxImageCount);
    }
    return vk::SwapchainCreateInfoKHR{
        .surface = surface,
        .minImageCount = images,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment,
        .preTransform = caps.currentTransform,
        .compositeAlpha = *alpha,
        .presentMode = vk::PresentModeKHR::eFifo,
        .clipped = VK_TRUE,
    };
}

struct Slot {
    vk::raii::CommandPool pool;
    vk::raii::CommandBuffer command;
    vk::raii::Semaphore acquired;
    vk::raii::Fence finished;
    bool submitted = false;
};

Slot make_slot(const vk::raii::Device& device, std::uint32_t family) {
    auto pool = device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
    auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = *pool,
        .commandBufferCount = 1,
    });
    return {std::move(pool), std::move(commands.front()), device.createSemaphore({}),
            device.createFence(vk::FenceCreateInfo{.flags = vk::FenceCreateFlagBits::eSignaled})};
}

struct SwapImage {
    vk::Image image;
    vk::raii::ImageView view;
    vk::raii::Semaphore ready;
    vk::raii::Fence present_done{nullptr};
    bool pending = false;
};

struct Swapchain {
    vk::raii::SwapchainKHR handle;
    vk::Extent2D extent;
    std::vector<SwapImage> images;

    Swapchain(const vk::raii::Device& device, const vk::SwapchainCreateInfoKHR& info, bool present_fences)
        : handle(device.createSwapchainKHR(info)), extent(info.imageExtent) {
        const auto handles = handle.getImages();
        images.reserve(handles.size());
        for (const auto image : handles) {
            images.push_back(SwapImage{
                .image = image,
                .view = device.createImageView(vk::ImageViewCreateInfo{
                    .image = image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = info.imageFormat,
                    .subresourceRange = color_range,
                }),
                .ready = device.createSemaphore({}),
                .present_done = present_fences ? device.createFence({}) : vk::raii::Fence{nullptr},
            });
        }
    }
};

void clear_rect(const vk::raii::CommandBuffer& command, vk::Rect2D rect, std::array<float, 4> color) {
    const vk::ClearAttachment paint{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .colorAttachment = 0,
        .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.float32 = color}},
    };
    const vk::ClearRect area{.rect = rect, .layerCount = 1};
    command.clearAttachments(paint, area);
}

void draw_histogram(const vk::raii::CommandBuffer& command, vk::Extent2D extent,
                    std::span<const std::uint32_t> bins) {
    if (bins.empty() || extent.width < 100 || extent.height < 72 || bins.size() > 32) {
        return;
    }
    const auto panel_width = std::min(extent.width - 16, 244u);
    const auto panel_height = std::min(extent.height - 16, 100u);
    const auto width = static_cast<std::int32_t>(panel_width);
    const auto height = static_cast<std::int32_t>(panel_height);
    const auto max_bin = std::max(1u, *std::ranges::max_element(bins));
    const auto bin_width = (width - 16) / static_cast<std::int32_t>(bins.size());
    if (bin_width < 2) {
        return;
    }
    clear_rect(command, {{8, 8}, {panel_width, panel_height}}, {0.016f, 0.020f, 0.029f, 1.0f});
    clear_rect(command, {{16, height - 1}, {panel_width - 16, 1}}, {0.35f, 0.40f, 0.48f, 1.0f});
    for (std::size_t i = 0; i < bins.size(); ++i) {
        if (!bins[i]) {
            continue;
        }
        const auto bar_height = std::max(1u, static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(bins[i]) * (panel_height - 16) / max_bin));
        const auto x = 16 + bin_width * static_cast<std::int32_t>(i);
        const auto y = height - 1 - static_cast<std::int32_t>(bar_height);
        const std::array color = i < 4 ? std::array{0.10f, 0.82f, 0.64f, 1.0f} :
                                 i < 8 ? std::array{0.93f, 0.61f, 0.15f, 1.0f} :
                                         std::array{0.89f, 0.23f, 0.23f, 1.0f};
        clear_rect(command, {{x, y}, {static_cast<std::uint32_t>(bin_width - 1), bar_height}}, color);
    }
}

void record_frame(const vk::raii::CommandBuffer& command, const SwapImage& image, vk::Extent2D extent,
                  const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                  const DebugUtils& debug, const std::string& frame_label, const GuestDrawLabel& guest) {
    const vk::ImageMemoryBarrier2 to_color{
        .srcStageMask = color_stage,
        .dstStageMask = color_stage,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image.image,
        .subresourceRange = color_range,
    };
    const vk::ImageMemoryBarrier2 to_present{
        .srcStageMask = color_stage,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::ePresentSrcKHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image.image,
        .subresourceRange = color_range,
    };
    const vk::RenderingAttachmentInfo attachment{
        .imageView = *image.view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.float32 = clear}},
    };
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    {
        const DebugUtils::ScopedLabel frame(debug, command, frame_label.c_str());
        command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_color});
        {
            const DebugUtils::ScopedLabel pass(debug, command, "Swapchain clear pass", guest);
            command.beginRendering(vk::RenderingInfo{
                .renderArea = {{0, 0}, extent},
                .layerCount = 1,
                .colorAttachmentCount = 1,
                .pColorAttachments = &attachment,
            });
            if (!bins.empty()) {
                const DebugUtils::ScopedLabel overlay(debug, command, "Frame-time histogram");
                draw_histogram(command, extent, bins);
            }
            command.endRendering();
        }
        command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present});
    }
    command.end();
}

void wait_fence(const vk::raii::Device& device, vk::Fence fence) {
    if (device.waitForFences(fence, VK_TRUE, fence_timeout_ns) != vk::Result::eSuccess) {
        throw std::runtime_error("Timed out draining a Vulkan swapchain fence");
    }
}

} // namespace

static bool consume_injection(std::optional<WsiResultInjection>* pending, WsiResultInjection requested) noexcept {
    if (!pending || *pending != requested) {
        return false;
    }
    pending->reset();
    return true;
}

class WindowSwapchain::Impl {
public:
    Impl(HWND window, std::uint32_t frames, VulkanValidationLog& validation);
    ~Impl();
    FrameOutcome render(vk::Extent2D window, std::uint64_t revision, const std::array<float, 4>& clear,
                        std::span<const std::uint32_t> bins, const GuestDrawLabel& guest,
                        std::optional<WsiResultInjection>* injection);
    std::string_view device_name() const noexcept { return adapter_.graphics.properties.deviceName.data(); }

private:
    void drain();
    bool rebuild(vk::Extent2D window, std::uint64_t revision);

    VulkanLoader loader_;
    bool instance_maintenance_;
    bool debug_utils_enabled_ = false;
    vk::raii::Instance instance_;
    vk::raii::DebugUtilsMessengerEXT messenger_;
    DebugUtils debug_;
    vk::raii::SurfaceKHR surface_;
    Adapter adapter_;
    vk::raii::Device device_;
    vk::raii::Queue queue_;
    std::vector<Slot> slots_;
    std::optional<Swapchain> swapchain_;
    std::uint64_t revision_{};
    std::uint64_t recreations_{};
    std::uint64_t frame_sequence_{};
    std::uint32_t slot_mask_{};
    std::uint32_t next_slot_{};
    bool stale_ = true;
};

WindowSwapchain::Impl::Impl(HWND window, std::uint32_t frames, VulkanValidationLog& validation)
    : instance_maintenance_(loader_.supports_extensions(maintenance_extensions)),
      instance_(create_window_instance(loader_,
          std::span(maintenance_extensions).first(instance_maintenance_ ? maintenance_extensions.size() : 0),
          &debug_utils_enabled_, &validation)),
      messenger_(validation.watch(instance_)),
      debug_(debug_utils_enabled_),
      surface_(create_window_surface(instance_, NativeWindow{GetModuleHandleW(nullptr), window})),
      adapter_(select_adapter(instance_, *surface_, instance_maintenance_)),
      device_(make_device(adapter_)), queue_(device_.getQueue(adapter_.graphics.queue_family, 0)) {
    debug_.name(device_, *queue_, "Pirates graphics and present queue");
    slots_.reserve(frames);
    for (std::uint32_t slot = 0; slot < frames; ++slot) {
        slots_.push_back(make_slot(device_, adapter_.graphics.queue_family));
        if (debug_.enabled()) {
            const auto label = std::format("Present command buffer slot {}", slot);
            debug_.name(device_, *slots_.back().command, label.c_str());
        }
    }
}

WindowSwapchain::Impl::~Impl() {
    try {
        drain();
    } catch (...) {
        try {
            device_.waitIdle();
        } catch (...) {
            // On a lost device the remaining teardown is best effort.
        }
    }
}

void WindowSwapchain::Impl::drain() {
    if (!swapchain_) {
        return;
    }
    if (adapter_.present_fences) {
        for (const auto& slot : slots_) {
            if (slot.submitted) {
                wait_fence(device_, *slot.finished);
            }
        }
        for (const auto& image : swapchain_->images) {
            if (image.pending) {
                wait_fence(device_, *image.present_done);
            }
        }
    } else {
        // Core WSI has no present fence. Use the conventional idle point on rebuild and shutdown.
        queue_.waitIdle();
    }
    for (auto& slot : slots_) {
        slot.submitted = false;
    }
}

bool WindowSwapchain::Impl::rebuild(vk::Extent2D window, std::uint64_t revision) {
    try {
        const auto info = swapchain_info(adapter_.physical, *surface_, window, static_cast<std::uint32_t>(slots_.size()));
        if (!info) {
            return false;
        }
        drain();
        swapchain_.reset();
        swapchain_.emplace(device_, *info, adapter_.present_fences);
        revision_ = revision;
        stale_ = false;
        ++recreations_;
        if (debug_.enabled()) {
            const auto label = std::format("Pirates swapchain {}", recreations_);
            debug_.name(device_, *swapchain_->handle, label.c_str());
            for (std::size_t index = 0; index < swapchain_->images.size(); ++index) {
                const auto image_label = std::format("{} image {}", label, index);
                auto& image = swapchain_->images[index];
                debug_.name(device_, image.image, image_label.c_str());
                const auto view_label = image_label + " view";
                debug_.name(device_, *image.view, view_label.c_str());
            }
        }
        return true;
    } catch (const vk::OutOfDateKHRError&) {
        return false;
    }
}

FrameOutcome WindowSwapchain::Impl::render(vk::Extent2D window, std::uint64_t revision,
                                          const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                                          const GuestDrawLabel& guest, std::optional<WsiResultInjection>* injection) {
    if ((stale_ || revision != revision_) && !rebuild(window, revision)) {
        return {false, recreations_, slot_mask_, std::nullopt};
    }
    const auto submission_slot = next_slot_;
    auto& slot = slots_[submission_slot];
    if (slot.finished.getStatus() == vk::Result::eNotReady) {
        return {false, recreations_, slot_mask_, std::nullopt};
    }
    slot.submitted = false;
    std::uint32_t index{};
    // A failed acquire supplies neither a usable image nor a semaphore signal.
    auto acquire = vk::Result::eErrorOutOfDateKHR;
    if (!consume_injection(injection, WsiResultInjection::acquire_out_of_date)) {
        acquire = static_cast<vk::Result>(device_.getDispatcher()->vkAcquireNextImageKHR(
            static_cast<VkDevice>(*device_), static_cast<VkSwapchainKHR>(*swapchain_->handle), 0,
            static_cast<VkSemaphore>(*slot.acquired), VK_NULL_HANDLE, &index));
        if ((acquire == vk::Result::eSuccess || acquire == vk::Result::eSuboptimalKHR) &&
            consume_injection(injection, WsiResultInjection::acquire_suboptimal)) {
            acquire = vk::Result::eSuboptimalKHR;
        }
    }
    if (acquire == vk::Result::eNotReady || acquire == vk::Result::eTimeout || acquire == vk::Result::eErrorOutOfDateKHR) {
        stale_ = acquire == vk::Result::eErrorOutOfDateKHR;
        return {false, recreations_, slot_mask_, std::nullopt};
    }
    if (acquire != vk::Result::eSuccess && acquire != vk::Result::eSuboptimalKHR) {
        throw std::runtime_error("Could not acquire a Vulkan image: " + vk::to_string(acquire));
    }

    auto& image = swapchain_->images.at(index);
    if (image.pending) {
        wait_fence(device_, *image.present_done);
        device_.resetFences(*image.present_done);
        image.pending = false;
    }
    slot.pool.reset({});
    const auto frame_label = debug_.enabled() ? std::format("Frame {} | swapchain {} | image {}",
                                                            frame_sequence_ + 1, recreations_, index)
                                             : std::string{};
    record_frame(slot.command, image, swapchain_->extent, clear, bins, debug_, frame_label, guest);
    const vk::SemaphoreSubmitInfo wait{.semaphore = *slot.acquired, .stageMask = color_stage};
    const vk::SemaphoreSubmitInfo signal{.semaphore = *image.ready, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    const vk::CommandBufferSubmitInfo command{.commandBuffer = *slot.command};
    device_.resetFences(*slot.finished);
    queue_.submit2(vk::SubmitInfo2{
        .waitSemaphoreInfoCount = 1,
        .pWaitSemaphoreInfos = &wait,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &command,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &signal,
    }, *slot.finished);
    ++frame_sequence_;
    slot.submitted = true;
    slot_mask_ |= 1u << submission_slot;
    next_slot_ = (next_slot_ + 1) % static_cast<std::uint32_t>(slots_.size());

    const vk::Fence present_done = adapter_.present_fences ? *image.present_done : vk::Fence{};
    const vk::SwapchainPresentFenceInfoEXT fence_info{.swapchainCount = 1, .pFences = &present_done};
    const vk::PresentInfoKHR present{
        .pNext = adapter_.present_fences ? &fence_info : nullptr,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &*image.ready,
        .swapchainCount = 1,
        .pSwapchains = &*swapchain_->handle,
        .pImageIndices = &index,
    };
    auto status = static_cast<vk::Result>(queue_.getDispatcher()->vkQueuePresentKHR(
        static_cast<VkQueue>(*queue_), &static_cast<const VkPresentInfoKHR&>(present)));
    // Keep the real present queued so the wait semaphore and any present fence can retire.
    if (status == vk::Result::eSuccess || status == vk::Result::eSuboptimalKHR) {
        if (consume_injection(injection, WsiResultInjection::present_out_of_date)) {
            status = vk::Result::eErrorOutOfDateKHR;
        } else if (consume_injection(injection, WsiResultInjection::present_suboptimal)) {
            status = vk::Result::eSuboptimalKHR;
        }
    }
    const bool presented = status == vk::Result::eSuccess || status == vk::Result::eSuboptimalKHR;
    const bool rejected = status == vk::Result::eErrorOutOfDateKHR || status == vk::Result::eErrorSurfaceLostKHR ||
                          status == vk::Result::eErrorFullScreenExclusiveModeLostEXT;
    image.pending = adapter_.present_fences && (presented || rejected);
    if (!presented && status != vk::Result::eErrorOutOfDateKHR) {
        throw std::runtime_error("Could not present a Vulkan image: " + vk::to_string(status));
    }
    stale_ = acquire == vk::Result::eSuboptimalKHR || status != vk::Result::eSuccess;
    return {presented, recreations_, slot_mask_, submission_slot};
}

WindowSwapchain::WindowSwapchain(void* hwnd, std::uint32_t frames_in_flight, VulkanValidationLog& validation)
    : impl_(std::make_unique<Impl>(static_cast<HWND>(hwnd), frames_in_flight, validation)) {}
WindowSwapchain::~WindowSwapchain() = default;

FrameOutcome WindowSwapchain::render(std::uint32_t width, std::uint32_t height, std::uint64_t revision,
                                     const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                                     const GuestDrawLabel& guest, std::optional<WsiResultInjection>* injection) {
    return impl_->render({width, height}, revision, clear, bins, guest, injection);
}

std::string_view WindowSwapchain::device_name() const noexcept { return impl_->device_name(); }

} // namespace pirates::smoke
