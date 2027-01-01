#include "win32_swapchain.hpp"
#include "win32_d3d9.hpp"
#include "vulkan_histogram.hpp"
#include "vulkan_wsi.hpp"
#include "vulkan_wsi_progress.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pirates::smoke {
namespace {

constexpr auto copy_stage = vk::PipelineStageFlagBits2::eCopy;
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
                                                        std::uint32_t frames_in_flight, bool bgra_upload) {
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
    auto usage = vk::ImageUsageFlags(vk::ImageUsageFlagBits::eColorAttachment);
    if (bgra_upload) {
        usage |= vk::ImageUsageFlagBits::eTransferDst;
    }
    if ((caps.supportedUsageFlags & usage) != usage) {
        throw std::runtime_error(bgra_upload ? "The presentation surface does not support BGRA transfer destinations"
                                             : "The presentation surface does not support color attachments");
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
    if (bgra_upload && (format.format != vk::Format::eB8G8R8A8Unorm ||
                        format.colorSpace != vk::ColorSpaceKHR::eSrgbNonlinear)) {
        throw std::runtime_error("The presentation surface has no B8G8R8A8 UNORM sRGB-nonlinear format");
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
        .imageUsage = usage,
        .preTransform = caps.currentTransform,
        .compositeAlpha = *alpha,
        .presentMode = vk::PresentModeKHR::eFifo,
        .clipped = VK_TRUE,
    };
}

struct BgraUpload {
    vk::raii::DeviceMemory memory{nullptr};
    vk::raii::Buffer buffer;
    vk::DeviceSize capacity;

    BgraUpload(const vk::raii::Device& device, const vk::PhysicalDeviceMemoryProperties& properties, vk::DeviceSize size)
        : buffer(device.createBuffer({.size = size, .usage = vk::BufferUsageFlagBits::eTransferSrc})), capacity(size) {
        const auto required = buffer.getMemoryRequirements();
        constexpr auto flags = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type) {
            if ((required.memoryTypeBits & (1u << type)) && (properties.memoryTypes[type].propertyFlags & flags) == flags) {
                memory = device.allocateMemory({.allocationSize = required.size, .memoryTypeIndex = type});
                buffer.bindMemory(*memory, 0);
                return;
            }
        }
        throw std::runtime_error("No Vulkan host-coherent memory for BGRA frame upload");
    }

    void stage(std::span<const std::byte> bytes) const {
        std::memcpy(memory.mapMemory(0, bytes.size()), bytes.data(), bytes.size());
        memory.unmapMemory();
    }
};

struct Slot {
    vk::raii::CommandPool pool;
    vk::raii::CommandBuffer command;
    vk::raii::Semaphore acquired;
    vk::raii::Fence finished;
    bool submitted = false;
    std::optional<BgraUpload> upload{};
    std::uint64_t retire_before{};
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
    bool has_present_requests{};
    std::optional<std::uint32_t> first_replacement_present{};
    bool replacement_reacquired{};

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

struct RetiredSwapchain {
    std::uint64_t generation;
    Swapchain chain;

    RetiredSwapchain(std::uint64_t old_generation, Swapchain&& old_chain) noexcept
        : generation(old_generation), chain(std::move(old_chain)) {}
};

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
                draw_frame_histogram(command, extent, bins);
            }
            command.endRendering();
        }
        command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present});
    }
    command.end();
}

void record_bgra_frame(const vk::raii::CommandBuffer& command, vk::Image image, vk::Extent2D extent,
                       vk::Buffer upload, const DebugUtils& debug, const std::string& frame_label,
                       const GuestDrawLabel& guest) {
    const vk::ImageMemoryBarrier2 to_transfer{
        .srcStageMask = copy_stage,
        .dstStageMask = copy_stage,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = color_range,
    };
    const vk::ImageMemoryBarrier2 to_present{
        .srcStageMask = copy_stage,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::ePresentSrcKHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = color_range,
    };
    const vk::BufferImageCopy copy{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {extent.width, extent.height, 1},
    };
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    {
        const DebugUtils::ScopedLabel frame(debug, command, frame_label.c_str());
        const DebugUtils::ScopedLabel pass(debug, command, "Swapchain BGRA frame upload", guest);
        command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_transfer});
        command.copyBufferToImage(upload, image, vk::ImageLayout::eTransferDstOptimal, copy);
        command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present});
    }
    command.end();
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
    Impl(HWND window, std::uint32_t frames, VulkanValidationLog& validation, bool allow_present_fences, bool bgra_upload);
    ~Impl();
    FrameOutcome render(vk::Extent2D window, std::uint64_t revision, const std::array<float, 4>& clear,
                        std::span<const std::uint32_t> bins, const GuestDrawLabel& guest,
                        std::optional<WsiResultInjection>* injection, const Win32D3d9Frame* bgra);
    std::string_view device_name() const noexcept { return adapter_.graphics.properties.deviceName.data(); }
    bool uses_present_fences() const noexcept { return adapter_.present_fences; }
    std::size_t retired_chain_count() const noexcept { return retired_.size(); }
    std::string diagnostics(std::optional<std::size_t> slot = {}, std::optional<std::size_t> image = {}) const;

private:
    void wait_fence(vk::Fence fence, std::string_view stage,
                    std::optional<std::size_t> slot, std::optional<std::size_t> image) const;
    void drain();
    void retire_proven_chains(Slot& slot);
    bool rebuild(vk::Extent2D window, std::uint64_t revision);

    VulkanLoader loader_;
    const bool bgra_upload_;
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
    std::deque<RetiredSwapchain> retired_;
    std::uint64_t revision_{};
    std::uint64_t requested_revision_{};
    std::uint64_t recreations_{};
    std::uint64_t frame_sequence_{};
    std::uint32_t slot_mask_{};
    std::uint32_t next_slot_{};
    detail::WsiProgress progress_;
    bool stale_ = true;
};

WindowSwapchain::Impl::Impl(HWND window, std::uint32_t frames, VulkanValidationLog& validation,
                            bool allow_present_fences, bool bgra_upload)
    : bgra_upload_(bgra_upload),
      instance_maintenance_(allow_present_fences && loader_.supports_extensions(maintenance_extensions)),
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
            const auto label = std::format("Present frame slot {}", slot);
            const auto& resources = slots_.back();
            debug_.name(device_, *resources.pool, (label + " command pool").c_str());
            debug_.name(device_, *resources.command, (label + " command buffer").c_str());
            debug_.name(device_, *resources.acquired, (label + " acquire semaphore").c_str());
            debug_.name(device_, *resources.finished, (label + " render fence").c_str());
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

void WindowSwapchain::Impl::retire_proven_chains(Slot& slot) {
    const auto generation = std::exchange(slot.retire_before, 0);
    while (!retired_.empty() && retired_.front().generation < generation) {
        retired_.pop_front();
    }
}

std::string WindowSwapchain::Impl::diagnostics(std::optional<std::size_t> slot,
                                               std::optional<std::size_t> image) const {
    std::uint32_t submitted = 0;
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        if (slots_[index].submitted) { submitted |= 1u << index; }
    }
    return progress_.describe({
        .generation = recreations_,
        .active_revision = revision_,
        .requested_revision = requested_revision_,
        .submitted_frames = frame_sequence_,
        .next_slot = next_slot_,
        .slots = slots_.size(),
        .used_slots = slot_mask_,
        .submitted_slots = submitted,
        .retired_chains = retired_.size(),
        .present_fences = adapter_.present_fences,
        .stale = stale_,
        .slot = slot,
        .image = image,
    });
}

void WindowSwapchain::Impl::wait_fence(vk::Fence fence, std::string_view stage,
                                       std::optional<std::size_t> slot, std::optional<std::size_t> image) const {
    vk::Result result;
    try {
        result = device_.waitForFences(fence, VK_TRUE, fence_timeout_ns);
    } catch (const vk::SystemError& error) {
        throw std::runtime_error(std::format("{} failed: {}; {}", stage, error.what(), diagnostics(slot, image)));
    }
    if (result != vk::Result::eSuccess) {
        throw std::runtime_error(std::format("{} failed: {}; {}", stage, vk::to_string(result), diagnostics(slot, image)));
    }
}

void WindowSwapchain::Impl::drain() {
    if (!swapchain_ && retired_.empty()) {
        return;
    }
    if (adapter_.present_fences) {
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            const auto& slot = slots_[index];
            if (slot.submitted) {
                wait_fence(*slot.finished, "Vulkan render-slot fence drain", index, {});
            }
        }
        for (std::size_t index = 0; index < swapchain_->images.size(); ++index) {
            const auto& image = swapchain_->images[index];
            if (image.pending) {
                wait_fence(*image.present_done, "Vulkan present-image fence drain", {}, index);
            }
        }
    } else {
        // This waits for graphics submissions, including any proof below.
        // Unextended WSI has no equivalent proof for its last presents at shutdown.
        queue_.waitIdle();
    }
    for (auto& slot : slots_) {
        if (slot.retire_before) {
            retire_proven_chains(slot);
        }
        slot.submitted = false;
    }
}

bool WindowSwapchain::Impl::rebuild(vk::Extent2D window, std::uint64_t revision) {
    try {
        auto info = swapchain_info(adapter_.physical, *surface_, window, static_cast<std::uint32_t>(slots_.size()),
                                   bgra_upload_);
        if (!info) {
            return false;
        }
        drain();
        std::optional<Swapchain> unused;
        if (!adapter_.present_fences && swapchain_) {
            info->oldSwapchain = *swapchain_->handle;
            if (swapchain_->has_present_requests) {
                retired_.emplace_back(recreations_, std::move(*swapchain_));
            } else {
                unused.emplace(std::move(*swapchain_));
            }
        }
        // oldSwapchain becomes retired even if the Vulkan creation call fails.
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
                debug_.name(device_, *image.ready, (image_label + " render-complete semaphore").c_str());
                if (adapter_.present_fences) {
                    debug_.name(device_, *image.present_done, (image_label + " present fence").c_str());
                }
            }
        }
        return true;
    } catch (const vk::OutOfDateKHRError&) {
        return false;
    } catch (const vk::SystemError& error) {
        throw std::runtime_error(std::format("Vulkan swapchain rebuild failed: {}; {}", error.what(), diagnostics()));
    }
}

FrameOutcome WindowSwapchain::Impl::render(vk::Extent2D window, std::uint64_t revision,
                                          const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                                          const GuestDrawLabel& guest, std::optional<WsiResultInjection>* injection,
                                          const Win32D3d9Frame* bgra) {
    requested_revision_ = revision;
    if ((!swapchain_ || stale_ || revision != revision_) && !rebuild(window, revision)) {
        ++progress_.rebuild_retries;
        return {false, recreations_, slot_mask_, std::nullopt};
    }
    if (bgra) {
        const auto size = Win32D3d9Frame::bgra_size(bgra->width, bgra->height);
        if (!bgra_upload_ || !size || *size != bgra->bgra.size() ||
            bgra->width != swapchain_->extent.width || bgra->height != swapchain_->extent.height) {
            return {false, recreations_, slot_mask_, std::nullopt, true};
        }
    }
    const auto submission_slot = next_slot_;
    auto& slot = slots_[submission_slot];
    vk::Result fence_status;
    try {
        fence_status = slot.finished.getStatus();
    } catch (const vk::SystemError& error) {
        throw std::runtime_error(std::format("Vulkan render-slot fence query failed: {}; {}",
                                             error.what(), diagnostics(submission_slot)));
    }
    if (fence_status == vk::Result::eNotReady) {
        ++progress_.slot_busy;
        return {false, recreations_, slot_mask_, std::nullopt};
    }
    if (slot.retire_before) {
        retire_proven_chains(slot);
    }
    slot.submitted = false;
    if (bgra) {
        if (!slot.upload || slot.upload->capacity < bgra->bgra.size()) {
            slot.upload.emplace(device_, adapter_.physical.getMemoryProperties(), bgra->bgra.size());
            const auto label = debug_.enabled() ? std::format("Present BGRA upload slot {}", submission_slot) : std::string{};
            debug_.name(device_, *slot.upload->buffer, label.c_str());
        }
        slot.upload->stage(bgra->bgra);
    }
    std::uint32_t index{};
    // A failed acquire supplies neither a usable image nor a semaphore signal.
    auto acquire = vk::Result::eErrorOutOfDateKHR;
    if (consume_injection(injection, WsiResultInjection::acquire_not_ready)) {
        acquire = vk::Result::eNotReady;
    } else if (consume_injection(injection, WsiResultInjection::acquire_timeout)) {
        acquire = vk::Result::eTimeout;
    } else if (!consume_injection(injection, WsiResultInjection::acquire_out_of_date)) {
        acquire = static_cast<vk::Result>(device_.getDispatcher()->vkAcquireNextImageKHR(
            static_cast<VkDevice>(*device_), static_cast<VkSwapchainKHR>(*swapchain_->handle), 0,
            static_cast<VkSemaphore>(*slot.acquired), VK_NULL_HANDLE, &index));
        if ((acquire == vk::Result::eSuccess || acquire == vk::Result::eSuboptimalKHR) &&
            consume_injection(injection, WsiResultInjection::acquire_suboptimal)) {
            acquire = vk::Result::eSuboptimalKHR;
        }
    }
    const auto disposition = progress_.acquire(static_cast<VkResult>(acquire));
    if (disposition == detail::WsiAcquire::retry || disposition == detail::WsiAcquire::rebuild) {
        stale_ = disposition == detail::WsiAcquire::rebuild;
        return {false, recreations_, slot_mask_, std::nullopt};
    }
    if (disposition == detail::WsiAcquire::failed) {
        throw std::runtime_error(std::format("Could not acquire a Vulkan image: {}; {}",
                                             vk::to_string(acquire), diagnostics(submission_slot)));
    }

    auto& image = swapchain_->images.at(index);
    if (image.pending) {
        wait_fence(*image.present_done, "Vulkan reacquired-image present fence", submission_slot, index);
        device_.resetFences(*image.present_done);
        image.pending = false;
    }
    slot.pool.reset({});
    const auto frame_label = debug_.enabled() ? std::format("Frame {} | swapchain {} | image {} | slot {}",
                                                            frame_sequence_ + 1, recreations_, index, submission_slot)
                                             : std::string{};
    if (bgra) {
        record_bgra_frame(slot.command, image.image, swapchain_->extent, *slot.upload->buffer, debug_, frame_label, guest);
    } else {
        record_frame(slot.command, image, swapchain_->extent, clear, bins, debug_, frame_label, guest);
    }
    const vk::SemaphoreSubmitInfo wait{.semaphore = *slot.acquired, .stageMask = bgra ? copy_stage : color_stage};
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
    if (swapchain_->first_replacement_present == index && !swapchain_->replacement_reacquired) {
        // The slot fence proves the acquire signal was consumed after this replacement image's first present.
        slot.retire_before = recreations_;
        swapchain_->replacement_reacquired = true;
    }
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
    if (!adapter_.present_fences) {
        const bool accepted = status == vk::Result::eSuccess || status == vk::Result::eSuboptimalKHR;
        swapchain_->has_present_requests |= accepted || status == vk::Result::eErrorOutOfDateKHR ||
            status == vk::Result::eErrorSurfaceLostKHR || status == vk::Result::eErrorFullScreenExclusiveModeLostEXT;
        if (accepted && !retired_.empty() && !swapchain_->first_replacement_present) {
            swapchain_->first_replacement_present = index;
        }
    }
    // Keep the real present queued so the wait semaphore and any present fence can retire.
    if (status == vk::Result::eSuccess || status == vk::Result::eSuboptimalKHR) {
        if (consume_injection(injection, WsiResultInjection::present_out_of_date)) {
            status = vk::Result::eErrorOutOfDateKHR;
        } else if (consume_injection(injection, WsiResultInjection::present_suboptimal)) {
            status = vk::Result::eSuboptimalKHR;
        }
    }
    const bool presented = status == vk::Result::eSuccess || status == vk::Result::eSuboptimalKHR;
    progress_.present(static_cast<VkResult>(status));
    const bool rejected = status == vk::Result::eErrorOutOfDateKHR || status == vk::Result::eErrorSurfaceLostKHR ||
                          status == vk::Result::eErrorFullScreenExclusiveModeLostEXT;
    image.pending = adapter_.present_fences && (presented || rejected);
    if (!presented && status != vk::Result::eErrorOutOfDateKHR) {
        throw std::runtime_error(std::format("Could not present a Vulkan image: {}; {}",
                                             vk::to_string(status), diagnostics(submission_slot, index)));
    }
    stale_ = acquire == vk::Result::eSuboptimalKHR || status != vk::Result::eSuccess;
    return {presented, recreations_, slot_mask_, submission_slot};
}

WindowSwapchain::WindowSwapchain(void* hwnd, std::uint32_t frames_in_flight, VulkanValidationLog& validation,
                                 bool allow_present_fences, bool bgra_upload)
    : impl_(std::make_unique<Impl>(static_cast<HWND>(hwnd), frames_in_flight, validation, allow_present_fences,
                                   bgra_upload)) {}
WindowSwapchain::~WindowSwapchain() = default;

FrameOutcome WindowSwapchain::render(std::uint32_t width, std::uint32_t height, std::uint64_t revision,
                                     const std::array<float, 4>& clear, std::span<const std::uint32_t> bins,
                                     const GuestDrawLabel& guest, std::optional<WsiResultInjection>* injection,
                                     const Win32D3d9Frame* bgra) {
    return impl_->render({width, height}, revision, clear, bins, guest, injection, bgra);
}

std::string_view WindowSwapchain::device_name() const noexcept { return impl_->device_name(); }
bool WindowSwapchain::uses_present_fences() const noexcept { return impl_->uses_present_fences(); }
std::string WindowSwapchain::diagnostics() const { return impl_->diagnostics(); }
std::size_t WindowSwapchain::retired_chain_count() const noexcept { return impl_->retired_chain_count(); }

} // namespace pirates::smoke
