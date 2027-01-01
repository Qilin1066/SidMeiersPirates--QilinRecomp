#include "fsr3_temporal_inputs.hpp"
#ifdef PIRATES_TEST_SOURCE_FSR3
#include "vulkan_display_overlay.hpp"
#include "vulkan_fsr3_source.hpp"
#include "vulkan_surface_store.hpp"
#include "win32_d3d9.hpp"
#include "win32_presenter.hpp"
#else
#include "vulkan_fsr3.hpp"
#endif
#include "vulkan_smoke.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace pirates::smoke;
using Access = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;
using Stage = vk::PipelineStageFlagBits2;

constexpr vk::Extent2D render_size{128, 128};
constexpr vk::Extent2D display_size{256, 256};
constexpr vk::Format rgba = vk::Format::eR8G8B8A8Unorm;
constexpr vk::ImageSubresourceRange range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr vk::DeviceSize readback_bytes = vk::DeviceSize{display_size.width} * display_size.height * 4;
constexpr vk::DeviceSize scene_bytes = vk::DeviceSize{render_size.width} * render_size.height * 4;

using Rgb = std::array<std::uint8_t, 3>;

#ifdef PIRATES_TEST_SOURCE_FSR3
constexpr auto upload_bytes = 3 * scene_bytes;
constexpr auto display_scale = display_size.width / render_size.width;
static_assert(display_scale * render_size.height == display_size.height && sizeof(float) == 4);

struct Foreground {
    static constexpr std::uint32_t size = 32;
    std::uint32_t x, y;
    Rgb color;
    std::array<std::uint16_t, 2> motion;

    bool covers(std::uint32_t px, std::uint32_t py) const noexcept {
        return px >= x && px - x < size && py >= y && py - y < size;
    }

    bool near_edge(std::uint32_t px, std::uint32_t py) const noexcept {
        constexpr int margin = 8;
        constexpr int extent = size * display_scale;
        const auto dx = static_cast<int>(px) - static_cast<int>(x * display_scale);
        const auto dy = static_cast<int>(py) - static_cast<int>(y * display_scale);
        return dx >= -margin && dx < extent + margin && dy >= -margin && dy < extent + margin &&
               (dx < margin || dx >= extent - margin || dy < margin || dy >= extent - margin);
    }
};

struct PixelProbe {
    std::uint32_t x, y; // Render-resolution coordinates.
    Rgb expected;
};
#else
constexpr auto upload_bytes = scene_bytes;
#endif

struct Scene {
    Rgb left, right;
    std::uint32_t split;
#ifdef PIRATES_TEST_SOURCE_FSR3
    std::array<std::uint16_t, 2> background_motion;
    Foreground foreground;
    std::array<PixelProbe, 2> probes;
#else
    float motion_x;
#endif
};

vk::raii::DeviceMemory allocate(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                               vk::MemoryRequirements requirements, vk::MemoryPropertyFlags flags) {
    const auto properties = physical.getMemoryProperties();
    for (std::uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (properties.memoryTypes[index].propertyFlags & flags) == flags) {
            return device.allocateMemory({.allocationSize = requirements.size, .memoryTypeIndex = index});
        }
    }
    throw std::runtime_error("No compatible Vulkan memory for the FSR 3 test");
}

struct Image {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    Fsr3Image description;
};

vk::ImageCreateInfo image_info(vk::Extent2D size, vk::Format format, vk::ImageUsageFlags usage) {
    return {
        .imageType = vk::ImageType::e2D, .format = format, .extent = {size.width, size.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal, .usage = usage,
    };
}

Image create_image(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, vk::Extent2D size,
                   vk::Format format, vk::ImageUsageFlags usage) {
    const auto info = image_info(size, format, usage);
    auto image = device.createImage(info);
    auto memory = allocate(physical, device, image.getMemoryRequirements(), vk::MemoryPropertyFlagBits::eDeviceLocal);
    image.bindMemory(*memory, 0);
    const Fsr3Image description{static_cast<VkImage>(*image), static_cast<const VkImageCreateInfo&>(info)};
    return {std::move(memory), std::move(image), description};
}

#ifdef PIRATES_TEST_SOURCE_FSR3
Fsr3Image describe_surface(const VulkanSurface& surface) {
    const auto& desc = surface.description();
    // The surface store creates exactly this one-sample, one-mip, optimal 2D image.
    const auto info = image_info(desc.extent, desc.format, desc.usage);
    return {static_cast<VkImage>(surface.image()), static_cast<const VkImageCreateInfo&>(info)};
}
#endif

void image_barrier(const vk::raii::CommandBuffer& command, vk::Image image, Layout old_layout, Layout new_layout,
                   vk::PipelineStageFlags2 source_stage, vk::AccessFlags2 source_access,
                   vk::PipelineStageFlags2 destination_stage, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source_stage, .srcAccessMask = source_access, .dstStageMask = destination_stage,
        .dstAccessMask = destination_access, .oldLayout = old_layout, .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = range,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

#ifndef PIRATES_TEST_SOURCE_FSR3
void clear_input(const vk::raii::CommandBuffer& command, vk::Image image, vk::ClearColorValue color, bool first) {
    image_barrier(command, image, first ? Layout::eUndefined : Layout::eShaderReadOnlyOptimal,
                  Layout::eTransferDstOptimal, first ? Stage::eNone : Stage::eComputeShader,
                  first ? Access::eNone : Access::eShaderSampledRead, Stage::eClear, Access::eTransferWrite);
    command.clearColorImage(image, Layout::eTransferDstOptimal, color, range);
    image_barrier(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                  Stage::eClear, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
}
#endif

void upload_input(const vk::raii::CommandBuffer& command, vk::Image image, vk::Buffer staging, bool first,
                  vk::DeviceSize offset = 0) {
    image_barrier(command, image, first ? Layout::eUndefined : Layout::eShaderReadOnlyOptimal,
                  Layout::eTransferDstOptimal, first ? Stage::eNone : Stage::eComputeShader,
                  first ? Access::eNone : Access::eShaderSampledRead, Stage::eCopy, Access::eTransferWrite);
    const vk::BufferImageCopy2 region{
        .bufferOffset = offset,
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {render_size.width, render_size.height, 1},
    };
    command.copyBufferToImage2({.srcBuffer = staging, .dstImage = image,
                                .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &region});
    image_barrier(command, image, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal,
                  Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderSampledRead);
}

void copy_output(const vk::raii::CommandBuffer& command, vk::Image output, vk::Buffer readback,
                 vk::DeviceSize offset = 0) {
    const vk::BufferImageCopy2 copy{
        .bufferOffset = offset,
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {display_size.width, display_size.height, 1},
    };
    command.copyImageToBuffer2({.srcImage = output, .srcImageLayout = Layout::eTransferSrcOptimal,
                                .dstBuffer = readback, .regionCount = 1, .pRegions = &copy});
}

#ifdef PIRATES_TEST_SOURCE_FSR3
constexpr std::array<std::uint8_t, 4> overlay_color{38, 91, 13, 119};

bool covers_overlay(std::uint32_t x, std::uint32_t y) {
    // Cross all three scene split positions and include a one-pixel-wide mark.
    return (x >= 108 && x < 145 && y >= 17 && y < 24) || (x == 33 && y >= 31 && y < 55);
}

void write_overlay(const vk::raii::DeviceMemory& memory) {
    auto* pixel = static_cast<std::uint8_t*>(memory.mapMemory(0, readback_bytes));
    for (std::uint32_t y = 0; y < display_size.height; ++y) {
        for (std::uint32_t x = 0; x < display_size.width; ++x) {
            const auto color = covers_overlay(x, y) ? overlay_color : std::array<std::uint8_t, 4>{};
            pixel = std::ranges::copy(color, pixel).out;
        }
    }
    memory.unmapMemory();
}

void upload_overlay(const vk::raii::CommandBuffer& command, vk::Image overlay, vk::Buffer staging) {
    image_barrier(command, overlay, Layout::eUndefined, Layout::eTransferDstOptimal,
                  Stage::eNone, Access::eNone, Stage::eCopy, Access::eTransferWrite);
    constexpr vk::BufferImageCopy2 copy{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {display_size.width, display_size.height, 1},
    };
    command.copyBufferToImage2({.srcBuffer = staging, .dstImage = overlay,
                               .dstImageLayout = Layout::eTransferDstOptimal, .regionCount = 1, .pRegions = &copy});
    image_barrier(command, overlay, Layout::eTransferDstOptimal, Layout::eGeneral,
                  Stage::eCopy, Access::eTransferWrite, Stage::eComputeShader, Access::eShaderStorageRead);
}

void check_overlay_pixels(const vk::raii::DeviceMemory& memory) {
    const auto* scene = static_cast<const std::uint8_t*>(memory.mapMemory(0, 2 * readback_bytes));
    const auto* composited = scene + readback_bytes;
    for (std::uint32_t y = 0; y < display_size.height; ++y) {
        for (std::uint32_t x = 0; x < display_size.width; ++x) {
            const bool covered = covers_overlay(x, y);
            for (std::size_t channel = 0; channel < overlay_color.size(); ++channel) {
                const auto expected = covered ?
                    overlay_color[channel] + (scene[channel] * (255u - overlay_color[3]) + 127u) / 255u :
                    scene[channel];
                const auto observed = unsigned{composited[channel]};
                if (std::abs(static_cast<int>(observed) - static_cast<int>(expected)) > (covered ? 1 : 0)) {
                    std::fprintf(stderr, "Post-upscale overlay at (%u, %u), channel %zu got %u, expected %u\n",
                                 x, y, channel, observed, expected);
                    memory.unmapMemory();
                    throw std::runtime_error("Post-upscale overlay differs from the native-resolution reference");
                }
            }
            scene += overlay_color.size();
            composited += overlay_color.size();
        }
    }
    memory.unmapMemory();
}

template<class Predicate>
PresenterStats wait_for_presenter(Win32Presenter& presenter, Predicate reached, const char* failure) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        presenter.check_failure();
        const auto state = presenter.stats();
        if (reached(state)) {
            return state;
        }
        if (state.closed || std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(failure);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void present_overlay_pixels(Win32Presenter& presenter, const vk::raii::DeviceMemory& memory, std::size_t frame) {
    const auto size = pirates::Win32D3d9Frame::bgra_size(display_size.width, display_size.height);
    if (!size || *size != readback_bytes) {
        throw std::runtime_error("Invalid FSR overlay readback size for BGRA presentation");
    }
    pirates::Win32D3d9Frame pixels{.width = display_size.width, .height = display_size.height,
                                  .guest_format = 21, .bgra = std::vector<std::byte>(*size)}; // A8R8G8B8.
    constexpr std::uint64_t hash_basis = 14695981039346656037ull;
    constexpr std::uint64_t hash_prime = 1099511628211ull;
    constexpr std::array bgra_order{2u, 1u, 0u, 3u};
    auto expected_hash = hash_basis;
    const auto* composited = static_cast<const std::uint8_t*>(memory.mapMemory(0, 2 * readback_bytes)) + readback_bytes;
    for (std::size_t offset = 0; offset < *size; offset += bgra_order.size()) {
        const auto* rgba_pixel = composited + offset;
        pixels.bgra[offset] = std::byte{rgba_pixel[2]};
        pixels.bgra[offset + 1] = std::byte{rgba_pixel[1]};
        pixels.bgra[offset + 2] = std::byte{rgba_pixel[0]};
        pixels.bgra[offset + 3] = std::byte{rgba_pixel[3]};
        for (const auto channel : bgra_order) {
            expected_hash = (expected_hash ^ rgba_pixel[channel]) * hash_prime;
        }
    }
    memory.unmapMemory();
    auto actual_hash = hash_basis;
    for (const auto byte : pixels.bgra) {
        actual_hash = (actual_hash ^ std::to_integer<std::uint8_t>(byte)) * hash_prime;
    }
    if (actual_hash != expected_hash) {
        throw std::runtime_error("The owned BGRA bytes differ from the verified RGBA readback");
    }

    const auto before = wait_for_presenter(presenter, [](const PresenterStats& state) {
        return state.drawable && state.width == display_size.width && state.height == display_size.height;
    }, "The FSR desktop fixture did not reach the readback extent");
    if (before.bgra_presented != frame || before.presented != frame ||
        !presenter.present_bgra(std::make_shared<const pirates::Win32D3d9Frame>(std::move(pixels)))) {
        throw std::runtime_error("The presenter did not accept the verified FSR frame");
    }
    // Only this fixture enqueues frames. Wait before publishing the next payload.
    const auto after = wait_for_presenter(presenter, [frame](const PresenterStats& state) {
        return state.bgra_presented > frame || state.bgra_discarded != 0;
    }, "The desktop swapchain did not acknowledge the verified FSR frame");
    if (after.bgra_presented != frame + 1 || after.presented != frame + 1 || after.bgra_discarded || after.coalesced) {
        throw std::runtime_error("The desktop swapchain did not acknowledge exactly one FSR BGRA frame");
    }
    std::printf("PASS: FSR HUD frame %zu queue-presented at %ux%u BGRA_HASH=%016llx\n",
                frame + 1, display_size.width, display_size.height, static_cast<unsigned long long>(actual_hash));
}
#endif

vk::raii::Device create_fsr_device(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    const auto core = physical.getFeatures();
    if (!core.shaderStorageImageWriteWithoutFormat) {
        throw std::runtime_error("The Vulkan FSR 3 test requires shader storage writes without a declared format");
    }
#ifdef PIRATES_TEST_SOURCE_FSR3
    const vk::PhysicalDeviceVulkan13Features enabled13{.synchronization2 = VK_TRUE};
#else
    const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
                                               vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features>();
    const auto& supported11 = features.get<vk::PhysicalDeviceVulkan11Features>();
    const auto& supported12 = features.get<vk::PhysicalDeviceVulkan12Features>();
    const auto& supported13 = features.get<vk::PhysicalDeviceVulkan13Features>();
    vk::PhysicalDeviceVulkan11Features enabled11{
        .storageBuffer16BitAccess = supported11.storageBuffer16BitAccess,
        .uniformAndStorageBuffer16BitAccess = supported11.uniformAndStorageBuffer16BitAccess,
        .storagePushConstant16 = supported11.storagePushConstant16,
    };
    vk::PhysicalDeviceVulkan12Features enabled12{.pNext = &enabled11, .shaderFloat16 = supported12.shaderFloat16};
    vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{
        .pNext = &enabled12, .computeDerivativeGroupLinear = VK_TRUE,
    };
    const vk::PhysicalDeviceVulkan13Features enabled13{
        .pNext = &derivatives, .subgroupSizeControl = supported13.subgroupSizeControl,
        .computeFullSubgroups = supported13.computeFullSubgroups, .synchronization2 = VK_TRUE,
    };
#endif
    constexpr float priority = 1;
    const vk::DeviceQueueCreateInfo queue{
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
#ifdef PIRATES_TEST_SOURCE_FSR3
    const vk::PhysicalDeviceFeatures enabled{
        .shaderStorageImageReadWithoutFormat = VK_TRUE, .shaderStorageImageWriteWithoutFormat = VK_TRUE,
    };
    return physical.createDevice({.pNext = &enabled13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                  .pEnabledFeatures = &enabled});
#else
    const char* extensions[] = {VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME};
    return physical.createDevice({.pNext = &enabled13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                  .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions,
                                  .pEnabledFeatures = &core});
#endif
}

bool matches_pixel(const std::uint8_t* pixels, std::uint32_t x, std::uint32_t y, const Rgb& expected) {
    const auto* pixel = pixels + (y * display_size.width + x) * 4;
    for (std::size_t channel = 0; channel < expected.size(); ++channel) {
        if (std::abs(int{pixel[channel]} - int{expected[channel]}) > 8) {
            std::fprintf(stderr, "FSR 3 at (%u, %u), channel %zu got %u, expected %u\n",
                         x, y, channel, unsigned{pixel[channel]}, unsigned{expected[channel]});
            return false;
        }
    }
    return true;
}

void check_pixels(const vk::raii::DeviceMemory& memory, const Scene& scene, const Scene* previous) {
#ifndef PIRATES_TEST_SOURCE_FSR3
    static_cast<void>(previous);
#endif
    const auto* pixels = static_cast<const std::uint8_t*>(memory.mapMemory(0, readback_bytes));
    const auto split = scene.split * display_size.width / render_size.width;
    bool matches = true;
    // Stay clear of the reconstruction taps at the viewport and the moving color boundary.
    for (std::uint32_t y = 8; y < display_size.height - 8 && matches; y += 3) {
        for (std::uint32_t x = 8; x < display_size.width - 8 && matches; x += 3) {
            if (x + 8 >= split && x <= split + 8) {
                continue;
            }
            const auto& background = x < split ? scene.left : scene.right;
#ifdef PIRATES_TEST_SOURCE_FSR3
            if (scene.foreground.near_edge(x, y) || (previous && previous->foreground.near_edge(x, y))) {
                continue;
            }
            const auto& expected = scene.foreground.covers(x / display_scale, y / display_scale)
                ? scene.foreground.color : background;
#else
            const auto& expected = background;
#endif
            if (!matches_pixel(pixels, x, y, expected)) {
                matches = false;
                break;
            }
        }
    }
#ifdef PIRATES_TEST_SOURCE_FSR3
    for (const auto& probe : scene.probes) {
        if (!matches_pixel(pixels, probe.x * display_scale + 1, probe.y * display_scale + 1, probe.expected)) {
            matches = false;
        }
    }
#endif
    memory.unmapMemory();
    if (!matches) {
        throw std::runtime_error("FSR 3 readback did not reproduce the moving synthetic scene");
    }
}

void write_scene(const vk::raii::DeviceMemory& memory, const Scene& scene) {
    auto* output = static_cast<std::uint8_t*>(memory.mapMemory(0, upload_bytes));
#ifdef PIRATES_TEST_SOURCE_FSR3
    auto* depth_output = output + scene_bytes;
    auto* motion_output = depth_output + scene_bytes;
#endif
    for (std::uint32_t y = 0; y < render_size.height; ++y) {
        for (std::uint32_t x = 0; x < render_size.width; ++x) {
            const auto& background = x < scene.split ? scene.left : scene.right;
#ifdef PIRATES_TEST_SOURCE_FSR3
            const auto foreground = scene.foreground.covers(x, y);
            const auto& color = foreground ? scene.foreground.color : background;
            const float depth = foreground ? 0.24f : 0.6f;
            const auto& motion = foreground ? scene.foreground.motion : scene.background_motion;
            std::memcpy(depth_output, &depth, sizeof(depth));
            std::memcpy(motion_output, motion.data(), sizeof(motion));
            depth_output += sizeof(depth);
            motion_output += sizeof(motion);
#else
            const auto& color = background;
#endif
            for (const auto component : color) {
                *output++ = component;
            }
            *output++ = 255;
        }
    }
    memory.unmapMemory();
}

void check_upscaling(const std::filesystem::path& dll, const vk::raii::PhysicalDevice& physical,
                     std::uint32_t family, bool present) {
    const auto device = create_fsr_device(physical, family);
    const auto queue = device.getQueue(family, 0);
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr auto input_usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
    constexpr auto output_usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                                  vk::ImageUsageFlagBits::eTransferDst;
    const auto depth = create_image(physical, device, render_size, vk::Format::eR32Sfloat, input_usage);
    const auto motion = create_image(physical, device, render_size, vk::Format::eR16G16Sfloat, input_usage);
#ifdef PIRATES_TEST_SOURCE_FSR3
    static_cast<void>(dll);
    VulkanSurfaceStore store(physical, device);
    const auto scene_id = store.create({rgba, render_size, input_usage});
    const auto output_id = store.create({rgba, display_size, output_usage});
    const auto scene_lease = store.acquire(scene_id);
    const auto output_lease = store.acquire(output_id);
    const auto color = describe_surface(*scene_lease);
    const auto output = describe_surface(*output_lease);
    VulkanFsr3Source fsr(physical, device, {true, true}, render_size, display_size);
    const auto overlay = create_image(physical, device, display_size, rgba,
                                      vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst);
    const auto overlay_view = device.createImageView({.image = *overlay.image, .viewType = vk::ImageViewType::e2D,
                                                      .format = rgba, .subresourceRange = range});
    const VulkanDisplayOverlay compositor(device, {output_lease->image(), output_lease->view()},
                                          {*overlay.image, *overlay_view}, display_size);
    vk::raii::DeviceMemory overlay_memory{nullptr};
    const auto overlay_staging = device.createBuffer({.size = readback_bytes, .usage = vk::BufferUsageFlagBits::eTransferSrc});
    overlay_memory = allocate(physical, device, overlay_staging.getMemoryRequirements(),
                              vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
    overlay_staging.bindMemory(*overlay_memory, 0);
    write_overlay(overlay_memory);
    constexpr auto frame_readback_bytes = 2 * readback_bytes;
    std::optional<Win32Presenter> presenter;
    if (present) {
        presenter.emplace(PresentationOptions{.bgra_upload = true},
                          PresentationExtent{display_size.width, display_size.height});
    }
#else
    static_cast<void>(present);
    const auto scene_image = create_image(physical, device, render_size, rgba, input_usage);
    const auto output_image = create_image(physical, device, display_size, rgba, output_usage);
    const auto color = scene_image.description;
    const auto output = output_image.description;
    constexpr Fsr3EnabledFeatures enabled{
        .compute_derivative_group_linear = true,
        .storage_write_without_format = true,
    };
    VulkanFsr3 fsr(dll, static_cast<VkPhysicalDevice>(*physical), static_cast<VkDevice>(*device),
                   device.getDispatcher()->vkGetDeviceProcAddr, enabled,
                   static_cast<const VkExtent2D&>(render_size), static_cast<const VkExtent2D&>(display_size));
    constexpr auto frame_readback_bytes = readback_bytes;
#endif
    const vk::Image color_handle{color.image};
    const vk::Image output_handle{output.image};

    vk::raii::DeviceMemory upload_memory{nullptr};
    const auto upload = device.createBuffer({.size = upload_bytes, .usage = vk::BufferUsageFlagBits::eTransferSrc});
    upload_memory = allocate(physical, device, upload.getMemoryRequirements(),
                             vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
    upload.bindMemory(*upload_memory, 0);
#ifdef PIRATES_TEST_SOURCE_FSR3
    constexpr Rgb left{64, 128, 192}, right{192, 96, 32}, foreground{222, 38, 50};
    constexpr Rgb cut_left{192, 64, 128}, cut_right{32, 80, 208}, cut_foreground{60, 222, 49};
    // R16G16_SFLOAT stores current-to-previous offsets in render pixels.
    constexpr std::array<std::uint16_t, 2> background_motion{0xc800, 0}; // (-8, 0)
    constexpr std::array<std::uint16_t, 2> foreground_motion{0xce00, 0xc880}; // (-24, -9)
    constexpr std::array scenes{
        Scene{left, right, 56, {}, {26, 45, foreground, {}},
              {PixelProbe{36, 59, foreground}, PixelProbe{72, 70, right}}},
        Scene{left, right, 64, background_motion, {50, 54, foreground, foreground_motion},
              {PixelProbe{36, 59, left}, PixelProbe{72, 70, foreground}}},
        Scene{cut_left, cut_right, 72, {}, {86, 33, cut_foreground, {}},
              {PixelProbe{60, 68, cut_left}, PixelProbe{102, 47, cut_foreground}}},
    };
#else
    constexpr std::array scenes{
        Scene{{64, 128, 192}, {192, 96, 32}, 56, 0.f},
        Scene{{64, 128, 192}, {192, 96, 32}, 64, -8.f},
        Scene{{192, 64, 128}, {32, 80, 208}, 72, 0.f},
    };
#endif
    for (std::size_t frame = 0; frame < scenes.size(); ++frame) {
        const bool first = frame == 0;
        const bool cut = frame == 2;
        const auto& scene = scenes[frame];
        write_scene(upload_memory, scene);
        vk::raii::DeviceMemory memory{nullptr};
        const auto readback = device.createBuffer({.size = frame_readback_bytes,
                                                   .usage = vk::BufferUsageFlagBits::eTransferDst});
        memory = allocate(physical, device, readback.getMemoryRequirements(),
                          vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
        readback.bindMemory(*memory, 0);
        const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
#ifdef PIRATES_TEST_SOURCE_FSR3
        if (first) {
            upload_overlay(command, *overlay.image, *overlay_staging);
        }
#endif
        upload_input(command, color_handle, *upload, first);
#ifdef PIRATES_TEST_SOURCE_FSR3
        upload_input(command, *depth.image, *upload, first, scene_bytes);
        upload_input(command, *motion.image, *upload, first, 2 * scene_bytes);
#else
        clear_input(command, *depth.image, vk::ClearColorValue{.float32 = std::array{0.6f, 0.f, 0.f, 0.f}}, first);
        clear_input(command, *motion.image, vk::ClearColorValue{.float32 = std::array{scene.motion_x, 0.f, 0.f, 0.f}}, first);
#endif
        image_barrier(command, output_handle, first ? Layout::eUndefined : Layout::eTransferSrcOptimal,
                      Layout::eTransferDstOptimal, first ? Stage::eNone : Stage::eCopy,
                      first ? Access::eNone : Access::eTransferRead, Stage::eClear, Access::eTransferWrite);
        command.clearColorImage(output_handle, Layout::eTransferDstOptimal, vk::ClearColorValue{.float32 = std::array<float, 4>{}}, range);
        image_barrier(command, output_handle, Layout::eTransferDstOptimal, Layout::eGeneral,
                      Stage::eClear, Access::eTransferWrite, Stage::eComputeShader,
                      Access::eShaderStorageRead | Access::eShaderStorageWrite);
        const auto jitter = fsr3_jitter(cut ? 0 : frame, render_size.width, display_size.width).value();
#ifdef PIRATES_TEST_SOURCE_FSR3
        fsr.record(command,
#else
        fsr.record(static_cast<VkCommandBuffer>(*command),
#endif
                   {.color = color, .depth = depth.description, .motion = motion.description,
                    .output = output, .jitter_x = jitter.x, .jitter_y = jitter.y, .reset = cut});
        image_barrier(command, output_handle, Layout::eGeneral, Layout::eTransferSrcOptimal,
                      Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        copy_output(command, output_handle, *readback);
#ifdef PIRATES_TEST_SOURCE_FSR3
        image_barrier(command, output_handle, Layout::eTransferSrcOptimal, Layout::eGeneral,
                      Stage::eCopy | Stage::eComputeShader, Access::eTransferRead | Access::eShaderStorageWrite,
                      Stage::eComputeShader, Access::eShaderStorageRead | Access::eShaderStorageWrite);
        compositor.record(command);
        image_barrier(command, output_handle, Layout::eGeneral, Layout::eTransferSrcOptimal,
                      Stage::eComputeShader, Access::eShaderStorageWrite, Stage::eCopy, Access::eTransferRead);
        copy_output(command, output_handle, *readback, readback_bytes);
#endif
        constexpr vk::MemoryBarrier2 host{
            .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
        };
        command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        const auto fence = device.createFence({});
        const vk::CommandBufferSubmitInfo work{.commandBuffer = *command};
#ifdef PIRATES_TEST_SOURCE_FSR3
        // Retire the IDs after recording. Only the leases keep both images alive through every fence.
        if (first && (!store.release(scene_id) || !store.release(output_id) ||
                      store.release(scene_id) || store.release(output_id))) {
            throw std::runtime_error("FSR 3 surface IDs were not retired before submission");
        }
#endif
        queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &work}, *fence);
        if (device.waitForFences(*fence, VK_TRUE, 30'000'000'000) != vk::Result::eSuccess) {
            device.waitIdle();
            throw std::runtime_error("FSR 3 readback timed out");
        }
        check_pixels(memory, scene, first ? nullptr : &scenes[frame - 1]);
#ifdef PIRATES_TEST_SOURCE_FSR3
        check_overlay_pixels(memory);
        if (presenter) {
            present_overlay_pixels(*presenter, memory, frame);
        }
#endif
    }
#ifdef PIRATES_TEST_SOURCE_FSR3
    if (presenter) {
        presenter->finish();
    }
#endif
}

bool supports_sdk(const vk::raii::PhysicalDevice& physical) {
#ifdef PIRATES_TEST_SOURCE_FSR3
    const auto features = physical.getFeatures();
    return features.shaderStorageImageReadWithoutFormat && features.shaderStorageImageWriteWithoutFormat;
#else
    const auto extensions = physical.enumerateDeviceExtensionProperties();
    if (!std::ranges::any_of(extensions, [](const auto& extension) {
            return std::string_view(extension.extensionName.data()) == VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
        })) {
        return false;
    }
    const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2,
                                               vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>();
    return features.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageWriteWithoutFormat &&
           features.get<vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR>().computeDerivativeGroupLinear;
#endif
}

#ifndef PIRATES_TEST_SOURCE_FSR3
void check_feature_gate(const vk::raii::PhysicalDevice& physical, std::uint32_t family) {
    const auto device = create_device(physical, family);
    for (const Fsr3EnabledFeatures enabled : {Fsr3EnabledFeatures{false, true}, Fsr3EnabledFeatures{true, false}}) {
        try {
            const VulkanFsr3 fsr({}, static_cast<VkPhysicalDevice>(*physical), static_cast<VkDevice>(*device),
                                 device.getDispatcher()->vkGetDeviceProcAddr, enabled,
                                 static_cast<const VkExtent2D&>(render_size),
                                 static_cast<const VkExtent2D&>(display_size));
        } catch (const std::invalid_argument& error) {
            if (std::string_view(error.what()).find("device must enable compute derivatives") != std::string_view::npos) {
                continue;
            }
            throw;
        }
        throw std::runtime_error("FSR SDK constructor accepted a device without every required enabled feature");
    }
}

#endif

bool run(const std::filesystem::path& dll, VulkanValidationLog& validation, bool feature_gate, bool present = false) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &validation);
    const auto messenger = validation.watch(instance);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        if (!adapter || !(physical.getQueueFamilyProperties()[adapter->queue_family].queueFlags &
                          vk::QueueFlagBits::eCompute)) {
            continue;
        }
#ifdef PIRATES_TEST_SOURCE_FSR3
        static_cast<void>(feature_gate);
#else
        if (feature_gate) {
            check_feature_gate(physical, adapter->queue_family);
            return true;
        }
#endif
        if (supports_sdk(physical)) {
            check_upscaling(dll, physical, adapter->queue_family, present);
            return true;
        }
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    try {
        VulkanValidationLog validation;
#ifdef PIRATES_TEST_SOURCE_FSR3
        const bool present = argc == 2 && std::string_view(argv[1]) == "--present";
        if (argc != 1 && !present) {
            throw std::invalid_argument("Expected no arguments or --present");
        }
        const bool supported = run({}, validation, false, present);
        validation.require_clean();
#else
        if (argc != 2) {
            throw std::invalid_argument("Pass the absolute path to the AMD Vulkan FSR loader DLL");
        }
        const bool feature_gate = std::string_view(argv[1]) == "--check-feature-gate";
        const bool supported = run(std::filesystem::path(argv[1]), validation, feature_gate);
        validation.require_clean();
        if (feature_gate) {
            if (!supported) {
                throw std::runtime_error("No Vulkan 1.3 graphics/compute device for the FSR 3 feature-gate test");
            }
            std::puts("PASS: FSR 3.1.6 rejects individually missing enabled features before loading the SDK");
            return 0;
        }
#endif
        if (!supported) {
#ifdef PIRATES_TEST_SOURCE_FSR3
            std::puts("SKIP: no Vulkan 1.3 device with formatless storage reads and writes");
#else
            std::puts("SKIP: no Vulkan 1.3 device with computeDerivativeGroupLinear and formatless storage writes");
#endif
            return 77;
        }
        std::puts("PASS: FSR 3.1.6 upscales a moving 128x128 scene to 256x256 and resets on a color cut");
#ifdef PIRATES_TEST_SOURCE_FSR3
        std::puts("PASS: same-device scene and output leases survive ID retirement through all three FSR fences");
        std::puts("PASS: independent foreground motion, old and new coverage, disocclusion and camera-cut reset");
        std::puts("PASS: post-upscale native-resolution overlay matches all 256x256 pixels on three frames");
#endif
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
